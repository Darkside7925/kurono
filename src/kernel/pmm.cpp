#include "../proc/stress.h"
#include "pmm.h"
#include "kmap.h"   // KERNEL_DIRECT_BASE for kurono.directmap
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/smp.h"   // cpu index for the cross-core pmm lock
#include "../proc/lockcheck.h"   // lockdep-lite: the pmm word guard is not a Spinlock

// the setup loader's base-kernel module (MB2 tag 3), 0/0 when none was passed.
// defined in kurono_kernel.cpp; Init extends the managed range to cover it.
extern "C" uint64_t g_kernel_module_phys;
extern "C" uint64_t g_kernel_module_len;

//  physical memory manager - bitmap frame allocator implementation

// static member definitions
uint64_t* PMM::bitmap       = nullptr;
uint16_t* PMM::refs         = nullptr;
uint8_t*  PMM::mapped_bits  = nullptr;   // one bit per frame, set while a user leaf pte points at it
uint64_t  PMM::bitmap_size  = 0;
// installed ram per the firmware map, before the 16 gb frame cap below; the task
// manager shows it next to the usable total so a 32 gb machine is not mis-stated.
static uint64_t g_installed_ram_bytes = 0;
uint64_t pmm_installed_ram_bytes() { return g_installed_ram_bytes; }
uint64_t  PMM::total_frames = 0;
uint64_t  PMM::usable_frames = 0;
uint64_t  PMM::used_frames  = 0;
uint64_t  PMM::search_hint  = 0;
// kurono.pmmhigh=1 test knob (set in Init): keep the next-fit hint at or above
// the old 16 gb cap so the newly managed range is used first.
static bool     g_pmm_high_first = false;
static uint64_t g_pmm_high_from = 0;    // 0 = the old 16 gb cap
static bool     g_lowkeep_off = false;  // kurono.pmm.lowkeep=0
static uint64_t g_pmm_high_floor = 0;   // frame index of the floor while the knob is on
// frames at or above the old 16 gb cap currently handed out, and the peak since
// the last ResetHighPeak. counted only when ram reaches past 16 gb (Init sets the
// boundary; it stays at ~0 otherwise). test reporting only, under the pmm lock.
static uint64_t g_hi_first = ~0ULL;
static uint64_t g_hi_used  = 0;
static uint64_t g_hi_peak  = 0;
static inline uint64_t hi_count(uint64_t start, uint64_t count) {
    uint64_t end = start + count;
    if (end <= g_hi_first) return 0;
    return end - (start > g_hi_first ? start : g_hi_first);
}
static inline void hi_add(uint64_t n) { if (n) { g_hi_used += n; if (g_hi_used > g_hi_peak) g_hi_peak = g_hi_used; } }
static inline void hi_sub(uint64_t n) { g_hi_used = g_hi_used > n ? g_hi_used - n : 0; }

// kurono.memcensus=1: one 32-bit allocation-site tag per frame (the caller's
// return address; the kernel links below 4 gb). null when off, so the only
// cost on a normal boot is one branch per allocation. a freed frame keeps its
// stale tag; the census only counts frames whose used bit is set.
static uint32_t* g_site = nullptr;
static bool      g_census_req = false;

// kurono.directmap=1: AllocBytes returns KERNEL_DIRECT_BASE + phys once the
// high-half map is installed by KernelVMM::InitDirectMap. AllocFrame and
// AllocContiguous keep returning physical frame numbers.
static bool g_direct_req = false;
static bool g_direct_on  = false;
// kurono.ptaudit=1:
static bool g_ptaudit = false;
static bool g_pttrace = false;
bool PMM::PtAudit() { return g_ptaudit; }
bool PMM::PtTrace() { return g_pttrace; }
static bool (*g_free_guard)(uint64_t phys, uint64_t ra) = nullptr;
void PMM::SetFreeGuard(bool (*fn)(uint64_t phys, uint64_t ra)) { g_free_guard = fn; }
static bool (*g_bulk_guard)(uint64_t phys) = nullptr;
void PMM::SetBulkFreeGuard(bool (*fn)(uint64_t phys)) { g_bulk_guard = fn; }
bool     PMM::DirectMapRequested() { return g_direct_req; }
bool     PMM::DirectMapOn()        { return g_direct_on; }
void     PMM::EnableDirectMap()    { if (g_direct_req) g_direct_on = true; }
void*    PMM::PhysToVirt(uint64_t phys) {
    return (void*)(uintptr_t)(g_direct_on ? KERNEL_DIRECT_BASE + phys : phys);
}
uint64_t PMM::VirtToPhys(uint64_t addr) {
    if (g_direct_on && KernelDirectAddr(addr)) return addr - KERNEL_DIRECT_BASE;
    return addr;
}
// the frame API takes a physical address, but direct-map blocks under
// kurono.directmap=1 are passed cast to u64. an address past ram top was ignored,
// so a user mapping lost its reference.
static inline uint64_t frame_addr(uint64_t a) {
    if (g_direct_on && KernelDirectAddr(a)) return a - KERNEL_DIRECT_BASE;
    return a;
}
static inline void site_tag(uint64_t start, uint64_t count, void* ra) {
    if (!g_site) return;
    uint32_t v = (uint32_t)(uintptr_t)ra;
    for (uint64_t j = 0; j < count; j++) g_site[start + j] = v;
}

extern "C" uint8_t kernel_start;       // link (virtual) range of the kernel
extern "C" uint8_t kernel_end;
extern "C" uint8_t kernel_phys_start;  // where the loader put it
extern "C" uint8_t kernel_phys_end;
extern "C" uint8_t kernel_boot_start;  // low stub + boot page tables + boot stack
extern "C" uint8_t kernel_boot_end;
extern "C" uint8_t user_image_ceiling; // top of the fixed low user image window

static uint64_t g_image_lo = 0, g_image_hi = 0;
static uint64_t g_image_full_hi = 0;       // virtual window top, fixed for the session
static bool     g_image_soft    = false;   // window released: allocators prefer other frames
static bool     g_window_keep   = false;   // kurono.window.keep=1: diagnose by keeping the boot reservation
static int      g_image_force   = 0;       // kurono.imgwin: 0 auto, 1 reserve, 2 demand
// kurono.imgwin.first=1 (stress test): once the window is released, hand its
// frames out FIRST instead of last, so page tables, heap and user pages all
// land on low frames a fixed image may shadow. finds raw identity accesses.
static bool     g_imgwin_first  = false;
// the frames the boot window reservation itself took: usable ram per the
// firmware map, free at that point, not one of the fixed kernel ranges.
// ReleaseImageWindow gives back exactly these. a firmware hole or any other
// boot reservation inside 1 mb..window top stays used. bit = frame - lo.
static constexpr uint64_t WIN_RAM_MAX_FRAMES = (1ULL << 30) / PAGE_SIZE;   // a 1 gb window at most
static uint64_t g_win_ram[WIN_RAM_MAX_FRAMES / 64];
static inline bool win_ram_test(uint64_t pa) {
    if (pa < g_image_lo) return false;
    uint64_t i = (pa - g_image_lo) / PAGE_SIZE;
    return i < WIN_RAM_MAX_FRAMES && ((g_win_ram[i / 64] >> (i % 64)) & 1);
}
static inline void win_ram_set(uint64_t pa) {
    if (pa < g_image_lo) return;
    uint64_t i = (pa - g_image_lo) / PAGE_SIZE;
    if (i < WIN_RAM_MAX_FRAMES) g_win_ram[i / 64] |= 1ULL << (i % 64);
}
// the overlay windows, an 8 mb stack below 0x40200000 and the trampoline at 24 gb,
// are pinned because every process maps them. kurono.ovwin=reserve keeps them
// pinned, otherwise they are handed out last.
static constexpr uint64_t OV0_LO = 0x3FA00000ULL, OV0_HI = 0x40200000ULL;
static constexpr uint64_t OV1_LO = 0x600000000ULL, OV1_HI = 0x600001000ULL;
static constexpr int OV_FRAMES = (int)((OV0_HI - OV0_LO) / PAGE_SIZE) + 1;
static uint64_t g_ov_own[(OV_FRAMES + 63) / 64];
static bool     g_ov_released = false;
static bool     g_ov_keep     = false;   // kurono.ovwin=reserve
static inline int ov_bit(uint64_t pa) {
    if (pa >= OV0_LO && pa < OV0_HI) return (int)((pa - OV0_LO) / PAGE_SIZE);
    if (pa >= OV1_LO && pa < OV1_HI) return OV_FRAMES - 1;
    return -1;
}
static inline bool ov_own_test(uint64_t pa) {
    int b = ov_bit(pa);
    return b >= 0 && ((g_ov_own[b / 64] >> (b % 64)) & 1);
}
static void release_overlays();
static inline void ov_own_set(uint64_t pa) {
    int b = ov_bit(pa);
    if (b >= 0) g_ov_own[b / 64] |= 1ULL << (b % 64);
}
static uint64_t g_dump_lo = 0, g_dump_hi = 0;  // reserved panic minidump page
static uint64_t g_meta_lo = 0, g_meta_hi = 0;  // frame metadata (also inside the window on low ram)
static uint64_t g_fb_reserved_bytes = 0;   // mbi framebuffer span pinned in Init (accounting)

// warm switch ram window (kurono.ramwin=BASE,SIZE[,BASE,SIZE..], up to 4 pairs).
// when set, only frames inside these ranges ever enter the free pool: the rest of
// ram belongs to the other os that is frozen while kurono runs. the kernel image,
// the boot stub and the low fixed ranges sit in the kexec backup range instead
// (docs/warmswitch/PROTOCOL.md). zero ranges = the normal boot, unchanged.
static const int PMM_RAMWIN_MAX = 4;
static uint64_t g_ramwin_lo[PMM_RAMWIN_MAX], g_ramwin_hi[PMM_RAMWIN_MAX];
static int      g_ramwin_n = 0;
static uint64_t g_ramwin_refused = 0;   // FreeFrame calls refused for an out-of-window frame

static bool ramwin_in(uint64_t pa) {
    for (int i = 0; i < g_ramwin_n; i++)
        if (pa >= g_ramwin_lo[i] && pa < g_ramwin_hi[i]) return true;
    return false;
}

// one number: 0x hex, or decimal with an optional k/m/g suffix. advances p.
static bool ramwin_num(const char*& p, uint64_t& out) {
    uint64_t v = 0; int n = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        for (;; p++, n++) {
            char c = *p; uint64_t d;
            if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
            else break;
            if (n >= 16) return false;
            v = (v << 4) | d;
        }
    } else {
        for (; *p >= '0' && *p <= '9'; p++, n++) {
            if (n >= 19) return false;
            v = v * 10 + (uint64_t)(*p - '0');
        }
        if (*p == 'k' || *p == 'K') { v <<= 10; p++; }
        else if (*p == 'm' || *p == 'M') { v <<= 20; p++; }
        else if (*p == 'g' || *p == 'G') { v <<= 30; p++; }
    }
    if (n == 0) return false;
    out = v;
    return true;
}

static void ramwin_parse(const char* v) {
    const char* p = v;
    while (g_ramwin_n < PMM_RAMWIN_MAX) {
        uint64_t b = 0, sz = 0;
        if (!ramwin_num(p, b) || *p != ',') break;
        p++;
        if (!ramwin_num(p, sz)) break;
        uint64_t lo = (b + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        uint64_t hi = (b + sz) & ~(PAGE_SIZE - 1);
        if (b + sz > b && hi > lo) {
            g_ramwin_lo[g_ramwin_n] = lo;
            g_ramwin_hi[g_ramwin_n] = hi;
            g_ramwin_n++;
        }
        if (*p != ',') break;
        p++;
    }
    if (g_ramwin_n == 0) {
        SerialLogger::Log("[ramwin] kurono.ramwin= did not parse, ignored (whole ram managed)\r\n");
        return;
    }
    for (int i = 0; i < g_ramwin_n; i++) {
        SerialLogger::Log("[ramwin] window "); SerialLogger::LogDec(i);
        SerialLogger::Log(": "); SerialLogger::LogHex64(g_ramwin_lo[i]);
        SerialLogger::Log(" .. "); SerialLogger::LogHex64(g_ramwin_hi[i]);
        SerialLogger::Log("\r\n");
    }
}

// the kernel ranges below are resident for the whole session and are read
// through their identity addresses, so a user mapping over one of them would
// redirect those reads. everything else inside the low window is fair game for
// a fixed image once the window has been released.
static bool image_safe_phys(uint64_t pa) {
    uint64_t bs = (uint64_t)&kernel_boot_start, be = (uint64_t)&kernel_boot_end;
    uint64_t ks = (uint64_t)&kernel_phys_start, ke = (uint64_t)&kernel_phys_end;
    if (pa >= bs && pa < be) return true;
    if (pa >= ks && pa < ke) return true;
    if (g_dump_hi && pa >= g_dump_lo && pa < g_dump_hi) return true;
    return false;
}

// frames the boot window release must keep: the fixed kernel ranges above plus
// the pmm's own metadata, which can land inside the window on a machine too
// small to ever run a 300 mb image anyway.
static uint64_t g_fb_lo = 0, g_fb_hi = 0;   // mbi framebuffer span pinned in Init
static bool image_release_keep(uint64_t pa) {
    if (image_safe_phys(pa)) return true;
    if (g_meta_hi && pa >= g_meta_lo && pa < g_meta_hi) return true;
    if (g_fb_hi && pa >= g_fb_lo && pa < g_fb_hi) return true;   // a gop framebuffer in low ram
    return false;
}

static inline bool frame_window_protected(uint64_t idx) {
    uint64_t a = idx * PAGE_SIZE;
    if (g_ov_released && ov_bit(a) >= 0) return true;   // released overlay: handed out last too
    if (!g_image_soft || !g_image_full_hi) return false;
    return a >= g_image_lo && a < g_image_full_hi;
}


// these mutators are re-entered from the #pf stack-grow handler, so cli makes each
// atomic against a fault. smp also needs a lock, recursive per cpu.
namespace {
volatile uint32_t g_pmm_lock_word  = 0;
volatile int      g_pmm_lock_owner = -1;
struct PmmIrqGuard {
    uint64_t f;
    bool nested;
    PmmIrqGuard() {
        __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(f) :: "memory");
        int cpu = (int)SMP::CpuIndex();
        if (g_pmm_lock_owner == cpu) { nested = true; return; }
        nested = false;
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&g_pmm_lock_word, &expected, 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
            do { __asm__ __volatile__("pause" ::: "memory"); }
            while (__atomic_load_n(&g_pmm_lock_word, __ATOMIC_RELAXED) != 0);
        }
        g_pmm_lock_owner = cpu;
        // lockdep-lite (kurono.lockcheck): a custom word lock, so it registers
        // and reports by hand.  one step per non-nested hold, like the guard.
        if (__builtin_expect(g_lockcheck_on, 0)) {
            static bool lc_reg = false;
            if (!lc_reg) { lc_reg = true; LockCheck::Register((const void*)&g_pmm_lock_word, LockCheck::RANK_PMM, "pmm"); }
            LockCheck::OnAcquire((const void*)&g_pmm_lock_word, (uint64_t)__builtin_return_address(0));
        }
    }
    ~PmmIrqGuard() {
        if (!nested) {
            if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnRelease((const void*)&g_pmm_lock_word);
            g_pmm_lock_owner = -1;
            __atomic_store_n(&g_pmm_lock_word, 0u, __ATOMIC_RELEASE);
        }
        if (f & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
    }
};
}

void PMM::SetFrame(uint64_t idx) {
    bitmap[idx / 64] |= (1ULL << (idx % 64));
}

void PMM::ClearFrame(uint64_t idx) {
    bitmap[idx / 64] &= ~(1ULL << (idx % 64));
}

bool PMM::TestFrame(uint64_t idx) {
    return (bitmap[idx / 64] & (1ULL << (idx % 64))) != 0;
}

bool PMM::IsFrameUsed(uint64_t phys_addr) {
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return true;
    return TestFrame(idx);
}

// count trailing zeros (find first set bit). returns 64 for v==0.
static inline int ctz64(uint64_t v) {
    if (v == 0) return 64;
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(v);
#else
    int n = 0;
    while (!(v & 1ULL)) { v >>= 1; n++; }
    return n;
#endif
}

// qword range that covers the released image window (frame / 64). qwords fully
// inside it can be skipped in one step instead of walking 64 protected bits
// with interrupts off.
static inline uint64_t window_qword_lo() { return g_image_lo / (PAGE_SIZE * 64); }
static inline uint64_t window_qword_hi() {
    return (g_image_full_hi + PAGE_SIZE * 64 - 1) / (PAGE_SIZE * 64);
}

// memory below 4 gb is scarce for cards, a kernel swap and 32 bit start code.
// requests look above 4 gb first, and up to 256 mb below is kept for limited
// requests; kurono.pmm.lowkeep=0 is the old order.
static const uint64_t LOW_LIMIT = 4ULL << 30;
static uint64_t g_keep_qlo = 0, g_keep_qhi = 0;
static uint64_t g_high_q = 0;          // first word of the high part, 0 = low and high alike
static bool     g_high_full = false;   // no free frame in the high part at the last look
static bool     g_rest_full = false;   // nothing but kept frames at the last look
static uint64_t g_low_hint_q = 0;
static inline bool low_kept(uint64_t qi) { return qi >= g_keep_qlo && qi < g_keep_qhi; }
static inline void low_note_free(uint64_t idx) {   // the pmm guard is held
    const uint64_t qi = idx / 64;
    if (g_high_q && qi >= g_high_q) g_high_full = false;
    else if (qi < g_low_hint_q) g_low_hint_q = qi;
    if (!low_kept(qi)) g_rest_full = false;
}

// the first free frame of the words [qlo, qhi), looking from start and around once.
static uint64_t first_free_word(uint64_t qlo, uint64_t qhi, uint64_t start, bool kept_ok) {
    if (qhi > PMM::GetBitmapQwords()) qhi = PMM::GetBitmapQwords();
    if (qlo >= qhi) return ~0ULL;
    if (start < qlo || start >= qhi) start = qlo;
    const uint64_t n = qhi - qlo;
    const bool win = g_image_soft && g_image_full_hi;   // the image window is skipped word by word
    const uint64_t wlo = win ? window_qword_lo() : 0, whi = win ? window_qword_hi() : 0;
    for (uint64_t i = 0, qi = start; i < n; i++, qi = qi + 1 == qhi ? qlo : qi + 1) {
        const uint64_t val = PMM::GetBitmapQword(qi);
        if (val == ~0ULL || (!kept_ok && low_kept(qi)) || (qi >= wlo && qi < whi)) continue;
        for (uint64_t inv = ~val; inv; inv &= inv - 1) {
            const uint64_t frame = qi * 64 + (uint64_t)ctz64(inv);
            if (frame >= PMM::GetTotalFrameCount()) break;
            if (!frame_window_protected(frame)) return frame;
        }
    }
    return ~0ULL;
}

uint64_t PMM::FindFreeFrame() {
    uint64_t qwords = bitmap_size;
    if (qwords == 0) return ~0ULL;

    if (g_high_q) {
        if (!g_high_full) {
            const uint64_t f = first_free_word(g_high_q, qwords, search_hint / 64, true);
            if (f != ~0ULL) { search_hint = f + 1; return f; }
            g_high_full = true;
        }
        if (!g_rest_full) {
            const uint64_t f = first_free_word(0, g_high_q, g_low_hint_q, false);
            if (f != ~0ULL) { g_low_hint_q = f / 64; return f; }
        }
        // then the image window, without the walk over all of memory below
        if (g_image_soft && g_image_full_hi)
            for (uint64_t qi = window_qword_lo(); qi < window_qword_hi() && qi < qwords; qi++)
                if (bitmap[qi] != ~0ULL && !low_kept(qi)) {
                    const uint64_t f = qi * 64 + (uint64_t)ctz64(~bitmap[qi]);
                    if (f < total_frames) return f;
                }
    }
    uint64_t start_q = search_hint / 64;
    if (start_q >= qwords) start_q = 0;
    uint64_t kept = ~0ULL;
    if (g_rest_full) {
        kept = first_free_word(g_keep_qlo, g_keep_qhi, 0, true);
        if (kept != ~0ULL) return kept;
        g_rest_full = false;
    }
    uint64_t win_qlo = 0, win_qhi = 0;
    if (g_image_soft && g_image_full_hi) {
        win_qlo = window_qword_lo();
        win_qhi = window_qword_hi();
        // do not start the search inside the reserved-for-images window: scan
        // the range after it first and wrap; the window is still visited last
        // as the fallback.
        if (start_q >= win_qlo && start_q < win_qhi) start_q = win_qhi % qwords;
    }

    // after the image window is released, ordinary kernel allocations prefer
    // frames outside it so the low range stays available for a fixed-address
    // image; if nothing outside is free the window is used as a fallback. the
    // search order itself (next-fit from search_hint, wrapping once) is the
    // same as before.
    uint64_t fallback = ~0ULL;
    if (g_imgwin_first && g_image_soft && g_image_full_hi) {
        // stress order: the released window first, lowest frame first.
        for (uint64_t qi = win_qlo; qi < win_qhi && qi < qwords; qi++) {
            uint64_t inv = ~bitmap[qi];
            while (inv) {
                uint64_t frame = qi * 64 + (uint64_t)ctz64(inv);
                if (frame >= total_frames) break;
                if (frame_window_protected(frame)) { search_hint = frame + 1; return frame; }
                inv &= inv - 1;
            }
        }
        if (g_ov_released) {
            for (uint64_t a = OV0_LO; a < OV0_HI; a += PAGE_SIZE) {
                uint64_t f = a / PAGE_SIZE;
                if (f < total_frames && !TestFrame(f)) { search_hint = f + 1; return f; }
            }
        }
    }
    for (uint64_t pass = 0; pass < qwords; pass++) {
        uint64_t qi = (start_q + pass) % qwords;
        uint64_t val = bitmap[qi];
        if (val == ~0ULL) continue;
        if (low_kept(qi)) {
            if (kept == ~0ULL) kept = qi * 64 + (uint64_t)ctz64(~val);
            continue;
        }

        if (g_image_soft && qi >= win_qlo && qi < win_qhi) {
            // whole qword inside the window: remember its first free frame and
            // move on without walking the other bits.
            if (fallback == ~0ULL) {
                uint64_t f = qi * 64 + (uint64_t)ctz64(~val);
                if (f < total_frames) fallback = f;
            }
            continue;
        }

        uint64_t inv = ~val;
        while (inv) {
            int bit = ctz64(inv);
            uint64_t frame = qi * 64 + (uint64_t)bit;
            if (frame >= total_frames) break;
            if (!frame_window_protected(frame)) {
                search_hint = frame + 1;
                return frame;
            }
            if (fallback == ~0ULL) fallback = frame;
            inv &= inv - 1;
        }
    }
    if (fallback != ~0ULL) { search_hint = fallback + 1; return fallback; }
    if (kept < total_frames) { g_rest_full = true; return kept; }
    return ~0ULL;
}

// a frame with a live USER leaf pte must never go back to the allocator. Otherwise a parked
// thread stack can be freed while still mapped and handed to another thread, and both threads
// write through their own ptes into the same page. The vmm leaf writers set and clear the bit,
// and AllocFrame checks it.
void PMM::MarkFrameMapped(uint64_t phys_addr, bool m) {
    phys_addr = frame_addr(phys_addr);
    if (!mapped_bits) return;
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return;
    if (m) __atomic_fetch_or (&mapped_bits[idx >> 3], (uint8_t)(1u << (idx & 7)), __ATOMIC_RELAXED);
    else   __atomic_fetch_and(&mapped_bits[idx >> 3], (uint8_t)~(1u << (idx & 7)), __ATOMIC_RELAXED);
}
bool PMM::IsFrameMapped(uint64_t phys_addr) {
    phys_addr = frame_addr(phys_addr);
    if (!mapped_bits) return false;
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return false;
    return (mapped_bits[idx >> 3] >> (idx & 7)) & 1;
}

uint64_t PMM::AllocFrame() {
    const uint64_t phys = TakeFrame(__builtin_return_address(0));
    if (!phys) return 0;
    // zero-on-alloc: scrub the frame so we never hand out stale data. outside the lock
    // and with interrupts as they were: it is marked used, nobody else can get it
    uint64_t* p = (uint64_t*)PhysToVirt(phys);
    for (int i = 0; i < (int)(PAGE_SIZE / 8); i++) p[i] = 0;
    return phys;
}

uint64_t PMM::TakeFrame(void* site) {
    PmmIrqGuard _g;
    // refuse to hand out a frame that still has a live USER leaf pte pointing at it. Such a frame
    // escaped into the free pool, so the event is logged (the log names the free path that let it
    // go), the frame is leaked, and another one is picked. Retries are bounded. A real event leaks 4k.
    uint64_t idx;
    for (int tries = 0; ; tries++) {
        idx = FindFreeFrame();
        if (idx == ~0ULL) {
            SerialLogger::Log("PMM: OUT OF MEMORY!\r\n");
            return 0;
        }
        if (!mapped_bits || tries >= 8 ||
            !((mapped_bits[idx >> 3] >> (idx & 7)) & 1)) break;
        static uint32_t s_dbl_logs = 0;
        if (s_dbl_logs < 8) {
            s_dbl_logs++;
            SerialLogger::Log("[DBLMAP] phys=");
            SerialLogger::LogHex64(idx * PAGE_SIZE);
            SerialLogger::Log(" refct=");
            SerialLogger::LogDec((int)refs[idx]);
            SerialLogger::Log(" free-while-mapped frame quarantined\r\n");
        }
        SetFrame(idx);   // leak it: mark used, never hand out
        used_frames++;
    }
    SetFrame(idx);
    refs[idx] = 1;
    used_frames++;
    hi_add(hi_count(idx, 1));
    site_tag(idx, 1, site);
    return idx * PAGE_SIZE;
}

void PMM::RetainFrame(uint64_t phys_addr) {
    PmmIrqGuard _g;
    phys_addr = frame_addr(phys_addr);
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return;
    if (!TestFrame(idx)) return;
    if (refs[idx] == 0xFFFF) return;  // saturate to prevent wraparound: FreeFrame never takes it back
    refs[idx]++;
}

uint32_t PMM::GetFrameRefCount(uint64_t phys_addr) {
    phys_addr = frame_addr(phys_addr);
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return 0;
    return refs[idx];
}

bool PMM::AllocFrameAt(uint64_t phys_addr) {
    if (phys_addr & (PAGE_SIZE - 1)) return false;
    PmmIrqGuard _g;
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return false;
    if (TestFrame(idx)) {
        // in reserved mode the frame at the image va is already ours: it is a
        // window reservation, not a real owner. hand it to the image page (the
        // identity alias then IS the page) instead of failing the load. a frame
        // with a live user pte belongs to someone else and is refused.
        bool window_owned = g_image_full_hi && !g_image_soft &&
                            phys_addr >= g_image_lo && phys_addr < g_image_full_hi &&
                            !image_release_keep(phys_addr) &&
                            !(mapped_bits && ((mapped_bits[idx >> 3] >> (idx & 7)) & 1));
        if (!window_owned) return false;
        refs[idx] = 1;
        uint64_t* p = (uint64_t*)PhysToVirt(phys_addr);
        for (int i = 0; i < (int)(PAGE_SIZE / 8); i++) p[i] = 0;
        return true;
    }
    // a frame with a live user leaf pte is not free, even when the bitmap says it is.
    // See the guard in AllocFrame.
    if (mapped_bits && ((mapped_bits[idx >> 3] >> (idx & 7)) & 1)) return false;
    SetFrame(idx);
    refs[idx] = 1;
    used_frames++;
    hi_add(hi_count(idx, 1));
    site_tag(idx, 1, __builtin_return_address(0));
    uint64_t* p = (uint64_t*)PhysToVirt(phys_addr);
    for (int i = 0; i < (int)(PAGE_SIZE / 8); i++) p[i] = 0;
    return true;
}

// the frames behind the fixed overlay windows are reserved and never handed out.
// a freed one could become a page table that every user space shadows with its stack.
static inline bool ov_reserved_frame(uint64_t phys) {
    if (g_ov_released) return false;   // released with the direct map: ordinary frames now
    return (phys >= 0x3FA00000ULL && phys < 0x40200000ULL) ||
           (phys >= 0x600000000ULL && phys < 0x600001000ULL);
}
static void ov_free_note(uint64_t phys, uint16_t r, uint64_t ra, int path) {
    static volatile uint32_t s_ov = 0;
    if (__atomic_fetch_add(&s_ov, 1, __ATOMIC_RELAXED) >= 16) return;
    SerialLogger::Log("[ovfree] overlay frame freed phys=0x"); SerialLogger::LogHex64(phys);
    SerialLogger::Log(" refs="); SerialLogger::LogDec((int)r);
    SerialLogger::Log(path == 2 ? " bulk-imgwin" : path ? " bulk" : " single");
    SerialLogger::Log(" ra=0x"); SerialLogger::LogHex64(ra);
    SerialLogger::Log("\r\n");
}

// frames that belong to nobody but the machine and the kernel image: the first mb, the boot stub, the
// image, the pmm's own tables. a free of one is always a mistake, and once in the pool it would be
// the next frame handed out (search_hint). refused, and the caller named.
static uint64_t g_never_freed = 0;
static bool never_freed(uint64_t phys) { return phys < 0x100000 || image_release_keep(phys); }
static void never_freed_note(uint64_t phys, uint64_t ra) {
    const uint64_t n = ++g_never_freed;   // under the pmm guard
    if (n > 8 && (n & (n - 1))) return;
    SerialLogger::Log("[pmm] refused the free of a reserved frame phys=0x"); SerialLogger::LogHex64(phys);
    SerialLogger::Log(" ra=0x"); SerialLogger::LogHex64(ra);
    SerialLogger::Log(" n="); SerialLogger::LogDec((int)n); SerialLogger::Log("\r\n");
}

void PMM::FreeFrame(uint64_t phys_addr) {
    STRESS_POINT();
    PmmIrqGuard _g;
    phys_addr = frame_addr(phys_addr);
    uint64_t idx = phys_addr / PAGE_SIZE;
    if (idx >= total_frames) return;
    if (!TestFrame(idx)) return;  // double-free guard

    // the count ran full once, so nobody knows how many still hold it: it is never freed
    if (refs[idx] == 0xFFFF) return;
    if (refs[idx] > 1) {
        refs[idx]--;
        return;
    }

    if (never_freed(phys_addr)) { never_freed_note(phys_addr, (uint64_t)(uintptr_t)__builtin_return_address(0)); return; }

    // reserved mode: a fixed-image page comes out of the window reservation, so
    // dropping it returns it to the reservation, not to the general pool. this
    // keeps the next claude launch working after firefox grew across the range.
    //
    if (g_image_full_hi && !g_image_soft && phys_addr >= g_image_lo &&
        phys_addr < g_image_full_hi && !image_release_keep(phys_addr)) {
        refs[idx] = 1;
        return;
    }

    if (g_free_guard && g_free_guard(phys_addr,
                                     (uint64_t)(uintptr_t)__builtin_return_address(0)))
        return;   // still a live paging structure.

    // kurono.ramwin: a frame outside the windows never joins the free pool, so
    // no allocator can hand it out later. it stays used; the first few are
    // logged with their caller.
    if (g_ramwin_n && !ramwin_in(phys_addr)) {
        uint64_t n = ++g_ramwin_refused;
        if (n <= 4) {
            SerialLogger::Log("[ramwin] refused free of out-of-window frame 0x");
            SerialLogger::LogHex64(phys_addr);
            SerialLogger::Log(" ra=0x");
            SerialLogger::LogHex64((uint64_t)(uintptr_t)__builtin_return_address(0));
            SerialLogger::Log("\r\n");
        }
        return;
    }
    if (ov_reserved_frame(phys_addr))
        ov_free_note(phys_addr, refs[idx], (uint64_t)(uintptr_t)__builtin_return_address(0), 0);   // [ovfree]
    refs[idx] = 0;
    ClearFrame(idx);
    used_frames--;
    hi_sub(hi_count(idx, 1));
    low_note_free(idx);

    if (idx < search_hint && idx >= g_pmm_high_floor) search_hint = idx;
}

static void bulk_set_frames(uint64_t start, uint64_t count,
                            uint64_t* bmp, uint64_t& used, uint64_t total) {
    uint64_t end = start + count;
    if (end > total) end = total;
    uint64_t i = start;

    while (i < end && (i % 64) != 0) {
        bmp[i / 64] |= (1ULL << (i % 64));
        used++;
        i++;
    }
    while (i + 64 <= end) {
        bmp[i / 64] = ~0ULL;
        used += 64;
        i += 64;
    }
    while (i < end) {
        bmp[i / 64] |= (1ULL << (i % 64));
        used++;
        i++;
    }
}

static void bulk_clear_frames(uint64_t start, uint64_t count,
                              uint64_t* bmp, uint64_t& used, uint64_t total) {
    uint64_t end = start + count;
    if (end > total) end = total;
    uint64_t i = start;

    while (i < end && (i % 64) != 0) {
        uint64_t mask = (1ULL << (i % 64));
        if (bmp[i / 64] & mask) {
            bmp[i / 64] &= ~mask;
            used--;
        }
        i++;
    }
    while (i + 64 <= end) {
        // count bits set, then clear whole qword
        uint64_t v = bmp[i / 64];
#if defined(__GNUC__) || defined(__clang__)
        used -= (uint64_t)__builtin_popcountll(v);
#else
        for (int b = 0; b < 64; b++) if (v & (1ULL << b)) used--;
#endif
        bmp[i / 64] = 0;
        i += 64;
    }
    while (i < end) {
        uint64_t mask = (1ULL << (i % 64));
        if (bmp[i / 64] & mask) {
            bmp[i / 64] &= ~mask;
            used--;
        }
        i++;
    }
}

// the first-fit scan treats the released image window as busy. the bitmap is
// committed under the guard and the caller zeroes the run afterwards, because
// zeroing 400 mb inside the guard stalled other cpus.
static void zero_run(uint64_t phys, uint64_t count) {
    if (!phys) return;
    size_t bytes = (size_t)count * PAGE_SIZE;
    uint8_t* p = (uint8_t*)PMM::PhysToVirt(phys);
    if (bytes < (64u << 10)) {
        // small runs: the compiler vectorises this loop to 16-byte stores, which
        // beats the string engine's setup cost below 64 kb.
        for (size_t z = 0; z < bytes / 8; z++) ((uint64_t*)p)[z] = 0;
        return;
    }
    // big runs, such as the 15 mb window pictures, go through rep stosq. Measured cold, 16 mb took
    // 726 us with the loop and 555 us with rep stosq. The pmm can run from an interrupt and is built
    // with -mno-sse, so this code must use general purpose registers only, no movdqa.
    size_t qwords = bytes >> 3;
    uint64_t zero = 0;
    __asm__ __volatile__("rep stosq" : "+D"(p), "+c"(qwords) : "a"(zero) : "memory");
    for (bytes &= 7; bytes; bytes--) *p++ = 0;
}

static inline bool overlay_word(uint64_t qi) {
    const uint64_t a = qi * 64 * PAGE_SIZE, b = a + 64 * PAGE_SIZE;
    return (a < OV0_HI && b > OV0_LO) || (a < OV1_HI && b > OV1_LO);
}

// first-fit over the frames [flo, fhi). a run of 64 frames or more is found word by word:
// walking the bits of every partly used word of a filled memory kept the interrupts of a cpu
// off for milliseconds, again and again while a driver asked in vain (0.43 s in a row on the
// laptop, the big syscall lock held). kept_ok: the kept run below 4 gb may be used.
static uint64_t alloc_contig_scan(uint64_t count, bool protect, uint64_t flo = 0, uint64_t fhi = ~0ULL,
                                  bool kept_ok = false, bool mapped_busy = false) {
    PmmIrqGuard _g;   // atomic vs the #pf stack-grow path (the run-scan below mutates the bitmap directly)
    if (fhi > PMM::GetTotalFrameCount()) fhi = PMM::GetTotalFrameCount();
    uint64_t win_qlo = 0, win_qhi = 0;
    if (protect) { win_qlo = window_qword_lo(); win_qhi = window_qword_hi(); }

    uint64_t run_start = 0;
    uint64_t run_len   = 0;

    for (uint64_t qi = flo / 64; qi * 64 < fhi; qi++) {
        const uint64_t base = qi * 64;
        uint64_t val = PMM::GetBitmapQword(qi);
        if (base < flo) val |= (1ULL << (flo - base)) - 1;
        if (base + 64 > fhi) val |= ~0ULL << (fhi - base);
        // the whole qword is image-window reservation: skip it without
        // walking its 64 protected frames.
        if (val == ~0ULL || (!kept_ok && low_kept(qi)) || (protect && qi >= win_qlo && qi < win_qhi)) {
            run_len = 0;
            continue;
        }
        if (protect && overlay_word(qi))
            for (int bit = 0; bit < 64; bit++)
                if (frame_window_protected(base + (uint64_t)bit)) val |= 1ULL << bit;
        // a free frame that still has a live user pte counts as used, the same rule as in AllocFrame.
        // It is not leaked here.
        if (mapped_busy && val != ~0ULL)
            for (uint64_t inv = ~val; inv; inv &= inv - 1)
                if (PMM::IsFrameMapped((base + (uint64_t)ctz64(inv)) * PAGE_SIZE)) val |= inv & (0 - inv);
        if (val == 0) {
            if (run_len == 0) run_start = base;
            run_len += 64;
        } else if (count >= 64) {
            const int lead = ctz64(val);
            if (lead) {
                if (run_len == 0) run_start = base;
                run_len += (uint64_t)lead;
            }
            if (run_len < count) {
                run_len = (uint64_t)__builtin_clzll(val);
                run_start = base + 64 - run_len;
            }
        } else {
            for (int bit = 0; bit < 64 && run_len < count; bit++) {
                if (val & (1ULL << bit)) { run_len = 0; continue; }
                if (run_len == 0) run_start = base + (uint64_t)bit;
                run_len++;
            }
        }
        if (run_len >= count) {
            PMM::CommitContiguous(run_start, count);
            return run_start * PAGE_SIZE;
        }
    }
    return 0;
}

uint64_t PMM::AllocContiguous(uint64_t count) {
    if (count == 0) return 0;
    if (count == 1) {
        uint64_t f = AllocFrame();
        if (f) site_tag(f / PAGE_SIZE, 1, __builtin_return_address(0));
        return f;
    }
    if (count > total_frames) return 0;
    bool protect = g_image_soft && g_image_full_hi != 0 && !g_imgwin_first;
    uint64_t phys = g_high_q ? alloc_contig_scan(count, protect, g_high_q * 64) : 0;
    if (!phys) phys = alloc_contig_scan(count, protect, 0, g_high_q ? g_high_q * 64 : ~0ULL);
    if (!phys && protect) phys = alloc_contig_scan(count, false);
    if (!phys && g_keep_qhi) phys = alloc_contig_scan(count, false, 0, ~0ULL, true);
    zero_run(phys, count);
    if (!phys) {
        SerialLogger::Log("PMM: AllocContiguous failed (");
        SerialLogger::LogDec((uint32_t)count);
        SerialLogger::Log(" frames requested)\r\n");
    }
    return phys;
}

void PMM::ReleaseReservedFrame(uint64_t idx) {   // caller holds the pmm guard
    if (idx >= total_frames || !TestFrame(idx)) return;
    ClearFrame(idx);
    refs[idx] = 0;
    if (used_frames) used_frames--;
    low_note_free(idx);
    if (idx < search_hint && idx >= g_pmm_high_floor) search_hint = idx;
}

uint64_t PMM::AllocContiguousIdentity(uint64_t count) {
    if (count == 0) return 0;
    if (count > total_frames) return 0;
    if (!g_image_soft || !g_image_full_hi) return AllocContiguous(count);
    uint64_t phys = alloc_contig_scan(count, true);   // never inside the released window
    if (!phys && g_keep_qhi) phys = alloc_contig_scan(count, true, 0, ~0ULL, true);
    zero_run(phys, count);
    if (!phys) {
        SerialLogger::Log("PMM: AllocContiguousIdentity failed (");
        SerialLogger::LogDec((uint32_t)count);
        SerialLogger::Log(" frames outside the image window)\r\n");
        return 0;
    }
    site_tag(phys / PAGE_SIZE, count, __builtin_return_address(0));
    return phys;
}

void PMM::CommitContiguous(uint64_t run_start, uint64_t count) {
    bulk_set_frames(run_start, count, bitmap, used_frames, total_frames);
    for (uint64_t j = 0; j < count; j++) refs[run_start + j] = 1;
    if (run_start + count >= g_pmm_high_floor) search_hint = run_start + count;
    hi_add(hi_count(run_start, count));
    site_tag(run_start, count, __builtin_return_address(0));
}

uint64_t PMM::GetBitmapQwords() { return bitmap_size; }
uint64_t PMM::GetBitmapQword(uint64_t i) { return bitmap[i]; }
uint64_t PMM::GetTotalFrameCount() { return total_frames; }

void PMM::FreeContiguous(uint64_t phys_addr, uint64_t count) {
    if (!phys_addr || count == 0) return;
    PmmIrqGuard _g;
    phys_addr = frame_addr(phys_addr);
    uint64_t start = phys_addr / PAGE_SIZE;
    if (start >= total_frames) return;
    if (count > total_frames - start) count = total_frames - start;

    // fast path: if all frames have refcount == 1, do bulk clear
    bool fast = true;
    for (uint64_t j = 0; j < count; j++) {
        if (g_bulk_guard && g_bulk_guard((start + j) * PAGE_SIZE)) { fast = false; break; }
        if (refs[start + j] != 1) { fast = false; break; }
        if (!TestFrame(start + j))  { fast = false; break; }
        if (never_freed((start + j) * PAGE_SIZE)) { fast = false; break; }   // FreeFrame refuses it
        if (g_ramwin_n && !ramwin_in((start + j) * PAGE_SIZE)) { fast = false; break; }   // per-frame path refuses it
    }
    if (fast) {
        if (ov_reserved_frame(start * PAGE_SIZE) || ov_reserved_frame((start + count - 1) * PAGE_SIZE) ||
            (!g_ov_released && start * PAGE_SIZE < 0x3FA00000ULL && (start + count) * PAGE_SIZE > 0x40200000ULL))
            ov_free_note(start * PAGE_SIZE, refs[start], (uint64_t)(uintptr_t)__builtin_return_address(0), 1);   // [ovfree]
        if (g_image_full_hi && !g_image_soft && start * PAGE_SIZE < g_image_full_hi &&
            (start + count) * PAGE_SIZE > g_image_lo)
            ov_free_note(start * PAGE_SIZE, refs[start], (uint64_t)(uintptr_t)__builtin_return_address(0), 2);   // [ovfree] reserved image window, bulk
        for (uint64_t j = 0; j < count; j++) refs[start + j] = 0;
        bulk_clear_frames(start, count, bitmap, used_frames, total_frames);
        hi_sub(hi_count(start, count));
        for (uint64_t j = start; j < start + count; j += 64) low_note_free(j);
        low_note_free(start + count - 1);
        if (start < search_hint && start >= g_pmm_high_floor) search_hint = start;
        return;
    }
    for (uint64_t j = 0; j < count; j++) {
        FreeFrame((start + j) * PAGE_SIZE);
    }
}

void* PMM::AllocBytes(size_t bytes) {
    if (bytes == 0) return nullptr;
    // overflow guard on round-up
    if (bytes > (size_t)-1 - (PAGE_SIZE - 1)) return nullptr;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t phys = AllocContiguous(pages);
    if (!phys) return nullptr;
    site_tag(phys / PAGE_SIZE, pages, __builtin_return_address(0));
    // AllocContiguous already zeroed the region
    return PhysToVirt(phys);
}

void PMM::FreeBytes(void* addr, size_t bytes) {
    if (!addr || bytes == 0) return;
    uint64_t phys = VirtToPhys(addr);
    if (bytes > (size_t)-1 - (PAGE_SIZE - 1)) return;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    FreeContiguous(phys, pages);
}

// boot-time helpers for Init
// a private copy of the firmware memory map, taken before the frame metadata is
// written. the metadata can now be large (refs are 2 bytes a frame: 64 mb at
// 128 gb), and on an mb1 boot the map lives in loader memory that the metadata
// write could reach.
namespace {
struct PmmRange { uint64_t base, end; uint32_t type; };
constexpr int PMM_MAX_RANGES = 512;
PmmRange g_ranges[PMM_MAX_RANGES];
int      g_range_count = 0;
bool     g_ranges_truncated = false;   // more entries than the copy holds

// fixed user virtual windows that overlay the kernel identity map in every user
// address space. the pmm never hands out the frames behind them, because a
// kernel write to such a frame through the identity map lands in the user page
// instead.
struct OverlayWin { uint64_t lo, hi; };
const OverlayWin g_overlay[] = {
    // the main stack of every user process, 8 mb below 0x40200000 (see
    // main-stack note in Init).
    { 0x3FA00000ULL, 0x40200000ULL },
    // ld-kurono's init trampoline page, mapped at 24 gb in every dynamic
    // process (linux/ld_kurono.cpp TRAMP_VA). harmless below the old 16 gb cap,
    // a live alias once ram above 24 gb is managed.
    { 0x600000000ULL, 0x600001000ULL },
};
constexpr int OVERLAY_COUNT = (int)(sizeof(g_overlay) / sizeof(g_overlay[0]));

bool g_pmm_selftest = false;   // kurono.pmmtest=1

inline bool span_overlaps(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
    return a0 < b1 && b0 < a1;
}

// whole-token cmdline scan, same rules as kurono_kernel's boot_has_token. returns
// a pointer just past "key" when the token starts with it, else nullptr.
const char* pmm_find_token(const char* cl, const char* key) {
    if (!cl || !key) return nullptr;
    int kl = 0; while (key[kl]) kl++;
    for (const char* p = cl; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        bool match = true;
        for (int i = 0; i < kl; i++) if (p[i] != key[i]) { match = false; break; }
        if (match) return p + kl;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return nullptr;
}

// true when every page of [lo, hi) is usable ram per the firmware map and no
// reserved entry overlaps it.
bool pmm_span_is_ram(uint64_t lo, uint64_t hi) {
    if (hi <= lo || g_ranges_truncated) return false;
    for (int i = 0; i < g_range_count; i++) {
        if (g_ranges[i].type != 1 && span_overlaps(lo, hi, g_ranges[i].base, g_ranges[i].end))
            return false;
    }
    uint64_t cur = lo;
    for (int guard = 0; cur < hi && guard < PMM_MAX_RANGES + 1; guard++) {
        bool advanced = false;
        for (int i = 0; i < g_range_count; i++) {
            const PmmRange& r = g_ranges[i];
            if (r.type != 1) continue;
            uint64_t rb = (r.base + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            uint64_t re = r.end & ~(PAGE_SIZE - 1);
            if (rb <= cur && cur < re) { cur = re; advanced = true; break; }
        }
        if (!advanced) return false;
    }
    return cur >= hi;
}
}  // namespace

// item 8: the 1 mb .. kernel_start window a high-linked kernel leaves for a
// fixed-address user image (claude at 0x200000, static musl at 0x400000). its
// frames are reserved in Init, so a user page there shadows nothing the kernel
// owns. empty with the classic low link (the kernel itself sits there).
bool PMM::ImageSafePhys(uint64_t pa) { return image_safe_phys(pa); }

static PmmRange g_usable_scratch[PMM_MAX_RANGES];
uint32_t PMM::GetUsableRanges(uint64_t* base, uint64_t* end, uint32_t max) {
    // sorted and with neighbours joined: firmware maps may list one piece per entry,
    // in any order, and a guest map of 2 mb needs one range over it. the answer is the
    // total number of joined ranges, also when only max of them fit.
    uint32_t n = 0;
    for (int i = 0; i < g_range_count; i++) {
        if (g_ranges[i].type != 1 || g_ranges[i].end <= g_ranges[i].base) continue;
        const PmmRange r = { g_ranges[i].base, g_ranges[i].end, 1 };
        uint32_t k = n;
        while (k && g_usable_scratch[k - 1].base > r.base) { g_usable_scratch[k] = g_usable_scratch[k - 1]; k--; }
        g_usable_scratch[k] = r;
        n++;
    }
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (m && g_usable_scratch[i].base <= g_usable_scratch[m - 1].end) {
            if (g_usable_scratch[i].end > g_usable_scratch[m - 1].end) g_usable_scratch[m - 1].end = g_usable_scratch[i].end;
        } else g_usable_scratch[m++] = g_usable_scratch[i];
    }
    const uint32_t put = m < max ? m : max;
    for (uint32_t i = 0; i < put; i++) { base[i] = g_usable_scratch[i].base; end[i] = g_usable_scratch[i].end; }
    return m;
}
bool PMM::IsRamFrame(uint64_t phys_addr) {
    phys_addr = frame_addr(phys_addr);
    if (phys_addr >= total_frames * PAGE_SIZE) return false;
    if (!g_range_count) return true;
    return pmm_span_is_ram(phys_addr, phys_addr + PAGE_SIZE);
}
bool PMM::IsInImageWindow(uint64_t va) {
    return g_image_full_hi && va >= g_image_lo && va < g_image_full_hi;
}
uint64_t PMM::ImageWindowHi() { return g_image_full_hi; }


uint64_t PMM::GetReservedFramebufferBytes() { return g_fb_reserved_bytes; }
// physical frames the low window currently costs: boot keeps the whole window
// reserved, once released only the pages backing a running fixed image (and
// the fixed kernel ranges inside it) are used.
uint64_t PMM::GetImageWindowBytes() {
    if (!g_image_full_hi) return 0;
    // released: the window pins nothing; frames handed out from it are counted
    // by whoever owns them (heap, user pages).
    if (g_image_soft) return 0;
    uint64_t n = 0;
    PmmIrqGuard _g;
    for (uint64_t addr = g_image_lo; addr < g_image_full_hi; addr += PAGE_SIZE) {
        uint64_t idx = addr / PAGE_SIZE;
        if (idx >= total_frames) break;
        if (TestFrame(idx) && win_ram_test(addr) && !image_release_keep(addr)) n++;
    }
    return n * PAGE_SIZE;
}
uint64_t PMM::GetOverlayBytes() {
    if (g_ov_released) return 0;
    uint64_t n = 0;
    for (int i = 0; i < OVERLAY_COUNT; i++) n += g_overlay[i].hi - g_overlay[i].lo;
    return n;
}

bool PMM::ImageWindowFullyReserved() {
    return g_image_hi != 0 && g_image_hi >= g_image_full_hi;
}

// hand the whole fixed-image window back to the allocator once boot is done.
// every frame in it is either the window's own reservation or one of the fixed
// kernel ranges above, so nothing a live kernel object owns can be freed here.
// after this the window costs no physical memory: pages become image backing
// one at a time, when a fixed-address program is actually mapped.
uint64_t PMM::MinidumpSlot() {
    if (g_dump_lo) return g_dump_lo;
    // before Init ran: same cut-off Init uses for the slot.
    return (total_frames * PAGE_SIZE) < (2ULL << 30) ? 0xF00000ULL : (uint64_t)&user_image_ceiling;
}

bool PMM::ReleaseImageWindow() {
    if (g_window_keep) return false;
    if (!g_image_full_hi || g_image_soft) return true;
    PmmIrqGuard _g;
    for (uint64_t addr = g_image_lo; addr < g_image_full_hi; addr += PAGE_SIZE) {
        uint64_t idx = addr / PAGE_SIZE;
        if (idx >= total_frames) break;
        if (!TestFrame(idx)) continue;
        // only what the window reservation took: a firmware hole, the kernel
        // ranges, the dump slot and the metadata inside the window stay.
        if (!win_ram_test(addr)) continue;
        if (image_release_keep(addr)) continue;   // kernel image / boot stub / dump / metadata
        if (g_ramwin_n && !ramwin_in(addr)) continue;   // kurono.ramwin: stays out of the pool
        ClearFrame(idx);
        if (used_frames) used_frames--;
        if (idx < search_hint && idx >= g_pmm_high_floor) search_hint = idx;
    }
    g_image_hi = g_image_lo;
    g_image_soft = true;
    return true;
}

// kept for callers that only know the keep_bytes form. the window is not a fixed
// reservation, so the entire window is released.
bool PMM::ReleaseImageWindowAbove(uint64_t keep_bytes) {
    (void)keep_bytes;
    return ReleaseImageWindow();
}

// above 1.75 gb with a claude image present, the fixed image window stays
// reserved; otherwise it is released and pages claimed one at a time.
// kurono.imgwin=reserve or demand forces either; keep this if claude stops launching.
bool PMM::FinalizeImageWindow(bool claude_present) {
    (void)claude_present;
    if (g_window_keep) return true;
    // with the high-half direct map on, the window frames go back to the pool and are
    // handed out last, so fork and several copies work. kurono.imgwin=reserve keeps
    // it pinned and kurono.directmap=0 reserves it; kurono.imgwin=demand forces it.
    bool demand = g_image_force == 2 || (g_image_force == 0 && g_direct_on);
    if (!demand) {
        g_image_soft = false;
        SerialLogger::Log("[pmm] user image window: reserved\r\n");
        return true;
    }
    ReleaseImageWindow();
    if (g_direct_on && !g_ov_keep) release_overlays();   // identity mode keeps them: that shadow is real there
    SerialLogger::Log(g_image_force == 2 ? "[pmm] user image window: demand-backed (forced)"
                                         : "[pmm] user image window: demand-backed (direct map)");
    if (g_imgwin_first) SerialLogger::Log(", window frames handed out first (kurono.imgwin.first)");
    SerialLogger::Log("\r\n");
    return false;
}

bool PMM::ImageWindowRamFrame(uint64_t pa) {
    pa &= ~(PAGE_SIZE - 1);
    if (g_ov_released && ov_own_test(pa)) return true;   // released overlay frame
    return g_image_soft && win_ram_test(pa) && !image_release_keep(pa);
}

// give the overlay windows' boot reservation back (direct map only).
static void release_overlays() {
    PmmIrqGuard _g;
    uint64_t n = 0;
    for (int w = 0; w < 2; w++) {
        uint64_t lo = w ? OV1_LO : OV0_LO, hi = w ? OV1_HI : OV0_HI;
        for (uint64_t addr = lo; addr < hi; addr += PAGE_SIZE) {
            uint64_t idx = addr / PAGE_SIZE;
            if (idx >= PMM::GetTotalFrameCount()) break;
            if (!ov_own_test(addr) || !PMM::IsFrameUsed(addr) || image_release_keep(addr)) continue;
            if (g_ramwin_n && !ramwin_in(addr)) continue;
            PMM::ReleaseReservedFrame(idx);
            n++;
        }
    }
    g_ov_released = true;
    SerialLogger::Log("[pmm] overlay windows released: ");
    SerialLogger::LogDec((uint32_t)(n * PAGE_SIZE / 1024));
    SerialLogger::Log(" kB\r\n");
}

// a fixed-address image maps its pages one at a time (see AllocFrameAt), so
// there is no whole-window reservation to take back. report success if the window
// was configured; a page whose identity frame is taken fails its own AllocFrameAt with oom.
bool PMM::TryReserveImageWindow() {
    return true;
}

bool PMM::IsUserOverlayRange(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return true;
    for (int i = 0; i < OVERLAY_COUNT; i++) {
        if (lo >= g_overlay[i].lo && hi <= g_overlay[i].hi) return true;
    }
    // the whole virtual window stays legal for a fixed image even after the
    // physical reservation was released.
    if (g_image_full_hi && lo >= g_image_lo && hi <= g_image_full_hi) return true;
    return false;
}

uint64_t PMM::CountUsedFramesFrom(uint64_t phys) {
    PmmIrqGuard _g;
    uint64_t idx = phys / PAGE_SIZE;
    uint64_t n = 0;
    while (idx < total_frames && (idx % 64) != 0) { if (TestFrame(idx)) n++; idx++; }
    while (idx + 64 <= total_frames) {
        n += (uint64_t)__builtin_popcountll(bitmap[idx / 64]);
        idx += 64;
    }
    while (idx < total_frames) { if (TestFrame(idx)) n++; idx++; }
    return n;
}

uint64_t PMM::HighFramesInUse() { PmmIrqGuard _g; return g_hi_used; }
uint64_t PMM::HighFramesPeak()  { PmmIrqGuard _g; return g_hi_peak; }
void     PMM::ResetHighPeak()   { PmmIrqGuard _g; g_hi_peak = g_hi_used; }

bool PMM::CensusOn() { return g_site != nullptr; }
uint32_t PMM::CensusSite(uint64_t idx) {
    return (g_site && idx < total_frames) ? g_site[idx] : 0;
}
bool PMM::CensusFrameUsed(uint64_t idx) {
    return idx < total_frames && TestFrame(idx);
}

uint64_t PMM::AllocContiguousBelow(uint64_t count, uint64_t max_phys) {
    if (count == 0) return 0;
    uint64_t limit = max_phys / PAGE_SIZE;
    if (limit > total_frames) limit = total_frames;
    if (count > limit) return 0;
    bool protect = g_image_soft && g_image_full_hi != 0 && !g_imgwin_first;
    const uint64_t low = LOW_LIMIT / PAGE_SIZE;
    uint64_t phys = 0;
    // a request that may lie above 4 gb goes there first and takes the kept run last
    if (limit > low && g_high_q) phys = alloc_contig_scan(count, protect, low, limit, false, true);
    if (!phys) phys = alloc_contig_scan(count, protect, 0, limit, false, true);
    if (!phys && g_keep_qhi) phys = alloc_contig_scan(count, protect, 0, limit, true, true);
    if (!phys && protect) phys = alloc_contig_scan(count, false, 0, limit, true, true);
    zero_run(phys, count);
    if (!phys) {
        // a driver in need asks again and again: one line a second is enough
        static uint32_t s_said = 0;
        const uint32_t now = Timer::GetRealMs();
        if (s_said && now - s_said < 1000u) return 0;
        s_said = now ? now : 1u;
        SerialLogger::Log("PMM: AllocContiguousBelow failed (");
        SerialLogger::LogDec((uint32_t)count);
        SerialLogger::Log(" frames below 0x");
        SerialLogger::LogHex64(max_phys);
        SerialLogger::Log(")\r\n");
    }
    return phys;
}

void* PMM::AllocBytesBelow(size_t bytes, uint64_t max_phys) {
    if (bytes == 0) return nullptr;
    if (bytes > (size_t)-1 - (PAGE_SIZE - 1)) return nullptr;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t phys = AllocContiguousBelow(pages, max_phys);
    if (phys) site_tag(phys / PAGE_SIZE, pages, __builtin_return_address(0));
    return phys ? PhysToVirt(phys) : nullptr;
}

// kurono.pmmtest=1: hand out every free frame through AllocFrame, chain them
// through their own first qword, fill the rest with a phys-derived pattern,
// verify the whole chain, then free it all. proves the identity map, the bitmap
// and the refcounts reach the new top of ram before anything else runs. a frame
// handed out twice breaks the chain count.
static void pmm_self_test() {
    const uint64_t K = 0x9E3779B97F4A7C15ULL;
    uint64_t free0 = PMM::GetFreeFrames();
    uint64_t hi0   = PMM::CountUsedFramesFrom(PMM::LEGACY_CAP_BYTES);
    SerialLogger::Log("[pmmtest] begin free_frames=");
    SerialLogger::LogDec((uint32_t)free0);
    SerialLogger::Log(" phys_top=0x");
    SerialLogger::LogHex64(PMM::GetPhysTop());
    SerialLogger::Log("\r\n");
    uint64_t head = 0, n = 0, above = 0, maxp = 0, bad = 0;
    for (uint64_t i = 0; i < free0; i++) {
        uint64_t f = PMM::AllocFrame();
        if (!f) { bad++; break; }
        uint64_t* p = (uint64_t*)PMM::PhysToVirt(f);
        p[0] = head;
        for (int w = 1; w < 512; w++) p[w] = f ^ ((uint64_t)w * K);
        head = f; n++;
        if (f >= PMM::LEGACY_CAP_BYTES) above++;
        if (f > maxp) maxp = f;
    }
    uint64_t hi_peak = PMM::CountUsedFramesFrom(PMM::LEGACY_CAP_BYTES) - hi0;
    uint64_t hi_ctr  = PMM::HighFramesInUse();
    uint64_t walked = 0, mism = 0;
    for (uint64_t cur = head; cur && walked <= n; walked++) {
        const uint64_t* p = (const uint64_t*)PMM::PhysToVirt(cur);
        for (int w = 1; w < 512; w++) {
            if (p[w] != (cur ^ ((uint64_t)w * K))) {
                if (mism < 4) {
                    SerialLogger::Log("[pmmtest] MISMATCH phys=0x");
                    SerialLogger::LogHex64(cur);
                    SerialLogger::Log(" word=");
                    SerialLogger::LogDec(w);
                    SerialLogger::Log("\r\n");
                }
                mism++;
                break;
            }
        }
        cur = p[0];
    }
    for (uint64_t cur = head, k = 0; cur && k < n; k++) {
        uint64_t next = *(const uint64_t*)PMM::PhysToVirt(cur);
        PMM::FreeFrame(cur);
        cur = next;
    }
    uint64_t free1 = PMM::GetFreeFrames();
    uint64_t hi1   = PMM::CountUsedFramesFrom(PMM::LEGACY_CAP_BYTES);
    bool pass = bad == 0 && mism == 0 && walked == n && free1 == free0 && hi1 == hi0 && n == free0 &&
                hi_ctr == above && PMM::HighFramesInUse() == 0;
    SerialLogger::Log("[pmmtest] frames=");
    SerialLogger::LogDec((uint32_t)n);
    SerialLogger::Log(" above16g=");
    SerialLogger::LogDec((uint32_t)above);
    SerialLogger::Log(" used_above16g_delta=");
    SerialLogger::LogDec((uint32_t)hi_peak);
    SerialLogger::Log(" hi_counter=");
    SerialLogger::LogDec((uint32_t)hi_ctr);
    SerialLogger::Log(" max_phys=0x");
    SerialLogger::LogHex64(maxp);
    SerialLogger::Log(" walked=");
    SerialLogger::LogDec((uint32_t)walked);
    SerialLogger::Log(" mismatches=");
    SerialLogger::LogDec((uint32_t)mism);
    SerialLogger::Log(" free_after=");
    SerialLogger::LogDec((uint32_t)free1);
    SerialLogger::Log(pass ? " PASS\r\n" : " FAIL\r\n");
}

// if u touch this and something crashes in firefox a week later, its this
void PMM::Init(multiboot_info_t* mbi) {
    SerialLogger::Log("PMM: Initializing physical memory manager...\r\n");

    // everything Init needs from the boot info is copied out first, before the
    // frame metadata is written anywhere.
    const char* cmdline = (mbi->flags & (1 << 2)) && mbi->cmdline
                          ? (const char*)(uintptr_t)mbi->cmdline : nullptr;
    uint64_t memcap_gb = 0;
    if (const char* v = pmm_find_token(cmdline, "kurono.memcap=")) {
        while (*v >= '0' && *v <= '9') { memcap_gb = memcap_gb * 10 + (uint64_t)(*v - '0'); v++; if (memcap_gb > 1000000) break; }
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.pmmtest=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_pmm_selftest = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.memcensus=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_census_req = true;
    }
    if (pmm_find_token(cmdline, "kurono.pmm.lowkeep=0")) g_lowkeep_off = true;
    if (const char* v = pmm_find_token(cmdline, "kurono.pmmhigh=4")) {   // from 4 gb, for a small vm: finds addresses cut to 32 bits
        (void)v; g_pmm_high_first = true; g_pmm_high_from = 4ull << 30;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.pmmhigh=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_pmm_high_first = true;
    }
    // the high-half direct map is the default; kurono.directmap=0 is the way
    // back to reaching frames through the boot identity map.
    g_direct_req = true;
    if (const char* v = pmm_find_token(cmdline, "kurono.directmap=0")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_direct_req = false;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.directmap=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_direct_req = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.ovwin=reserve")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_ov_keep = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.imgwin.first=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_imgwin_first = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.ptaudit=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_ptaudit = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.pttrace=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_pttrace = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.window.keep=1")) {
        if (*v == 0 || *v == ' ' || *v == '\t') g_window_keep = true;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.imgwin=")) {
        if (v[0] == 'r' && v[1] == 'e' && v[2] == 's') g_image_force = 1;
        else if (v[0] == 'd' && v[1] == 'e' && v[2] == 'm') g_image_force = 2;
    }
    if (const char* v = pmm_find_token(cmdline, "kurono.ramwin=")) ramwin_parse(v);
    bool have_fb = (mbi->flags & (1 << 12)) && mbi->framebuffer_addr != 0;
    uint64_t fb_base = 0, fb_end = 0;
    if (have_fb) {
        uint64_t fb_size = (uint64_t)mbi->framebuffer_pitch * mbi->framebuffer_height;
        fb_base = mbi->framebuffer_addr & ~(PAGE_SIZE - 1);
        fb_end  = mbi->framebuffer_addr + fb_size;
    }

    uint64_t max_addr = 0;
    bool have_mmap = (mbi->flags & (1 << 6)) != 0;

    if (have_mmap) {
        uint64_t mmap_end = mbi->mmap_addr + mbi->mmap_length;
        uint64_t offset = mbi->mmap_addr;

        while (offset < mmap_end) {
            MultibootMmapEntry* entry = (MultibootMmapEntry*)(uintptr_t)offset;
            // kurono.ramwin: a usable entry only counts where it overlaps a window.
            // the bitmap, the metadata placement and ram_top all follow.
            if (g_ramwin_n && entry->type == 1) {
                uint64_t e0 = entry->base_addr, e1 = entry->base_addr + entry->length;
                for (int w = 0; w < g_ramwin_n; w++) {
                    // the first page of window 0 is the warm-switch ram mailbox
                    // (PROTOCOL.md 7.3): leave it out of the usable input so the
                    // bitmap/metadata placement and the free pool never touch it,
                    // and WarmSwitch::Init zeroing it cannot wipe pmm state.
                    uint64_t wlo = g_ramwin_lo[w] + (w == 0 ? PAGE_SIZE : 0);
                    uint64_t lo = e0 > wlo ? e0 : wlo;
                    uint64_t hi = e1 < g_ramwin_hi[w] ? e1 : g_ramwin_hi[w];
                    if (hi <= lo) continue;
                    if (hi > max_addr) max_addr = hi;
                    if (g_range_count < PMM_MAX_RANGES) {
                        g_ranges[g_range_count].base = lo;
                        g_ranges[g_range_count].end  = hi;
                        g_ranges[g_range_count].type = 1;
                        g_range_count++;
                    } else {
                        g_ranges_truncated = true;
                    }
                }
                offset += entry->size + 4;
                continue;
            }
            // size the bitmap from usable ram only. reserved entries (bios,
            // pci hole, qemu's ~1tb hypertransport range on amd hosts) used to
            // push max_addr straight to the 16gb cap on every machine, so the
            // os thought it had 16gb and paid 8mb of refcounts for it.
            uint64_t region_end = entry->base_addr + entry->length;
            if (entry->type == 1 && region_end > max_addr) max_addr = region_end;
            if (g_range_count < PMM_MAX_RANGES) {
                g_ranges[g_range_count].base = entry->base_addr;
                g_ranges[g_range_count].end  = region_end;
                g_ranges[g_range_count].type = entry->type;
                g_range_count++;
            } else {
                static bool s_logged = false;
                if (!s_logged) { s_logged = true; SerialLogger::Log("PMM: WARNING - memory map has more than 512 entries, using the loader map directly\r\n"); }
                g_ranges_truncated = true;
            }
            offset += entry->size + 4;
        }
    } else if (mbi->flags & (1 << 0)) {
        max_addr = ((uint64_t)mbi->mem_upper + 1024) * 1024;
    } else {
        max_addr = 128ULL * 1024 * 1024;
    }

    // the managed range now follows the ram up to the boot identity map, or
    // kurono.memcap=N gb. efi's 1 gb pages above 512 gb cannot be demoted and stay unmanaged.
    uint64_t ram_top = max_addr;
    uint64_t ceiling = IDENTITY_CEIL_BYTES;
    if (memcap_gb >= 1 && (memcap_gb << 30) < ceiling) ceiling = memcap_gb << 30;
    if (max_addr > ceiling) max_addr = ceiling;

    // a setup-passed base-kernel module lives in low ram. the memory map marks its
    // pages reserved (convert_mb2_to_mb1 split the covering entry), which can
    // leave the highest usable range ending just below it; extend the managed
    // range so the direct map the installer reads the module through still covers
    // it. the frames stay used either way (they are reserved in the map).
    if (g_kernel_module_len) {
        uint64_t me = g_kernel_module_phys + g_kernel_module_len;
        if (me <= ceiling && me > max_addr) max_addr = me;
    }

    total_frames = max_addr / PAGE_SIZE;
    used_frames  = total_frames;

    uint64_t bitmap_bytes = (total_frames + 63) / 64 * 8;
    bitmap_size = bitmap_bytes / 8;
    uint64_t refs_bytes = total_frames * sizeof(uint16_t);
    uint64_t mapped_bytes = (total_frames + 7) / 8;
    uint64_t meta_bytes = bitmap_bytes + refs_bytes + mapped_bytes;

    // metadata goes after the kernel image when the firmware map allows it. the arrays
    // scale with ram and must avoid the kernel, low 1 mb, image and overlay windows and framebuffer.
    uint64_t boot_lo = (uint64_t)&kernel_boot_start;
    uint64_t boot_hi = (uint64_t)&kernel_boot_end;
    uint64_t kern_start_phys = (uint64_t)&kernel_phys_start;
    uint64_t kern_end_phys   = (uint64_t)&kernel_phys_end;

    // everything below the old kernel link base is legal for a low et_exec. below
    // 1.75 gb only the first 64 mb is offered, enough for static tools but not a 300 mb image.
    uint64_t win_hi = (uint64_t)&user_image_ceiling;
    if (ram_top < (1792ULL << 20) && win_hi > 0x4000000ULL) win_hi = 0x4000000ULL;
    if (win_hi <= 0x100000ULL) win_hi = 0;

    // panic minidump slots: below 2 gb the image starts at 16 mb, so use 15 mb;
    // above 2 gb use the top of the user image window, which is never mapped
    // by a process and so a panic write there is safe under any cr3. both are
    // reserved here so the allocator never hands them out.
    uint64_t dump_lo = (ram_top < (2ULL << 30)) ? 0xF00000ULL : win_hi;
    uint64_t dump_hi = dump_lo ? dump_lo + 4 * PAGE_SIZE : 0;   // struct is ~4.6 kb
    g_dump_lo = dump_lo;
    g_dump_hi = dump_hi;

    uint64_t first = (kern_end_phys + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    auto meta_ok = [&](uint64_t lo) -> bool {
        uint64_t hi = lo + meta_bytes;
        if (lo < 0x100000ULL || hi > max_addr || hi < lo) return false;
        if (span_overlaps(lo, hi, kern_start_phys & ~(PAGE_SIZE - 1), kern_end_phys)) return false;
        if (span_overlaps(lo, hi, boot_lo, boot_hi)) return false;
        if (dump_hi && span_overlaps(lo, hi, dump_lo, dump_hi)) return false;
        if (win_hi && span_overlaps(lo, hi, 0x100000ULL, win_hi)) return false;
        for (int i = 0; i < OVERLAY_COUNT; i++)
            if (span_overlaps(lo, hi, g_overlay[i].lo, g_overlay[i].hi)) return false;
        if (have_fb && span_overlaps(lo, hi, fb_base, fb_end)) return false;
        return !have_mmap || pmm_span_is_ram(lo, hi);
    };
    uint64_t meta_base = first;
    bool relocated = false;
    if (!meta_ok(first)) {
        // candidates: the start of every usable range, and the end of every
        // excluded span. lowest valid one at or above the kernel wins, else the
        // lowest valid one below it.
        uint64_t best_hi = ~0ULL, best_lo = ~0ULL;
        auto consider = [&](uint64_t c) {
            c = (c + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            if (!meta_ok(c)) return;
            if (c >= first) { if (c < best_hi) best_hi = c; }
            else            { if (c < best_lo) best_lo = c; }
        };
        for (int i = 0; i < g_range_count; i++) {
            if (g_ranges[i].type != 1) continue;
            consider(g_ranges[i].base < 0x100000ULL ? 0x100000ULL : g_ranges[i].base);
        }
        for (int i = 0; i < OVERLAY_COUNT; i++) consider(g_overlay[i].hi);
        if (have_fb) consider(fb_end);
        if (dump_hi) consider(dump_hi);
        if (win_hi) consider(win_hi);
        consider(first);
        consider(boot_hi);
        uint64_t pick = best_hi != ~0ULL ? best_hi : best_lo;
        if (pick != ~0ULL) {
            meta_base = pick;
            relocated = true;
        } else {
            // nothing fits: keep the old placement so the boot is no worse than
            // before, and say so.
            SerialLogger::Log("PMM: WARNING - no verified span for frame metadata, using kernel_end\r\n");
        }
    }

    g_meta_lo = meta_base;
    g_meta_hi = meta_base + meta_bytes;
    bitmap = (uint64_t*)(uintptr_t)meta_base;
    refs = (uint16_t*)(uintptr_t)(bitmap + bitmap_size);

    // qword-fill the bitmap (all 1s) and refs (all 0s) instead of byte-by-
    // byte; on multi-GB RAM these byte loops were a measurable chunk of boot
    // time. handle the sub-8-byte tail with a byte loop.
    uint64_t* bp64 = (uint64_t*)bitmap;
    uint64_t  bq   = bitmap_bytes >> 3;
    for (uint64_t i = 0; i < bq; i++) bp64[i] = 0xFFFFFFFFFFFFFFFFULL;
    uint8_t*  bp   = (uint8_t*)bitmap;
    for (uint64_t i = bq << 3; i < bitmap_bytes; i++) bp[i] = 0xFF;

    uint64_t* rp64 = (uint64_t*)refs;
    uint64_t  rq   = refs_bytes >> 3;
    for (uint64_t i = 0; i < rq; i++) rp64[i] = 0;
    uint8_t*  rp   = (uint8_t*)refs;
    for (uint64_t i = rq << 3; i < refs_bytes; i++) rp[i] = 0;

    // the mapped bit array sits right after refs. Its frames are reserved together with the refs
    // reservation below, and the loop rounds refs_end up to mapped_end.
    mapped_bits = (uint8_t*)refs + refs_bytes;
    for (uint64_t i = 0; i < mapped_bytes; i++) mapped_bits[i] = 0;

    SerialLogger::Log("PMM: Bitmap at 0x");
    SerialLogger::LogHex((uint64_t)bitmap);
    SerialLogger::Log(", ");
    SerialLogger::LogHex(bitmap_bytes);
    SerialLogger::Log(" bytes for ");
    SerialLogger::LogHex(total_frames);
    SerialLogger::Log(" frames\r\n");
    SerialLogger::Log("[pmm] ram_top=0x");
    SerialLogger::LogHex64(ram_top);
    SerialLogger::Log(" managed_top=0x");
    SerialLogger::LogHex64(max_addr);
    SerialLogger::Log(" memcap=");
    if (memcap_gb >= 1) { SerialLogger::LogDec((uint32_t)memcap_gb); SerialLogger::Log("gb"); }
    else SerialLogger::Log("none");
    SerialLogger::Log(" meta_kb=");
    SerialLogger::LogDec((uint32_t)(meta_bytes >> 10));
    SerialLogger::Log(relocated ? " meta=relocated@0x" : " meta=after-kernel@0x");
    SerialLogger::LogHex64(meta_base);
    SerialLogger::Log("\r\n");
    if (ram_top > max_addr) {
        SerialLogger::Log("[pmm] ram above 0x");
        SerialLogger::LogHex64(max_addr);
        SerialLogger::Log(memcap_gb >= 1 && (memcap_gb << 30) < IDENTITY_CEIL_BYTES
                          ? " left unmanaged (kurono.memcap)\r\n"
                          : " left unmanaged (beyond the 512 gb identity map)\r\n");
    }

    if (have_mmap) {
        auto free_ram = [&](uint64_t rbase, uint64_t rend) {
            uint64_t base = (rbase + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            uint64_t end  = rend & ~(PAGE_SIZE - 1);
            if (end > base) g_installed_ram_bytes += end - base;   // counts ram above the frame cap too

            uint64_t lim = end < max_addr ? end : (max_addr & ~(PAGE_SIZE - 1));
            for (uint64_t addr = base; addr < lim; addr += PAGE_SIZE) {
                uint64_t idx = addr / PAGE_SIZE;
                if (g_ramwin_n && !ramwin_in(addr)) continue;   // other os's ram
                if (idx < total_frames && TestFrame(idx)) {
                    ClearFrame(idx);
                    used_frames--;
                    usable_frames++;
                }
            }
        };
        if (!g_ranges_truncated) {
            for (int ri = 0; ri < g_range_count; ri++)
                if (g_ranges[ri].type == 1) free_ram(g_ranges[ri].base, g_ranges[ri].end);
        } else {
            // walk the loader's map directly. Copying it overflowed, so the metadata sits at kernel_end.
            uint64_t mmap_end = mbi->mmap_addr + mbi->mmap_length;
            for (uint64_t offset = mbi->mmap_addr; offset < mmap_end; ) {
                MultibootMmapEntry* entry = (MultibootMmapEntry*)(uintptr_t)offset;
                if (entry->type == 1) free_ram(entry->base_addr, entry->base_addr + entry->length);
                offset += entry->size + 4;
            }
        }
    } else {
        SerialLogger::Log("PMM: No mmap - using fallback (1MB..max_addr free)\r\n");
        for (uint64_t addr = 0x100000; addr < max_addr; addr += PAGE_SIZE) {
            uint64_t idx = addr / PAGE_SIZE;
            if (idx < total_frames && TestFrame(idx)) {
                ClearFrame(idx);
                used_frames--;
                usable_frames++;
            }
        }
    }

    for (uint64_t f = 0; f < (1024 * 1024) / PAGE_SIZE; f++) {
        if (f < total_frames && !TestFrame(f)) {
            SetFrame(f);
            used_frames++;
        }
    }

    // the low boot stub, its page tables and the boot stack are live for the
    // whole session (the vmm walks the boot-built tables through their identity
    // addresses).
    for (uint64_t addr = boot_lo & ~(PAGE_SIZE - 1); addr < boot_hi; addr += PAGE_SIZE) {
        uint64_t idx = addr / PAGE_SIZE;
        if (idx < total_frames && !TestFrame(idx)) {
            SetFrame(idx);
            used_frames++;
        }
    }
    if (dump_hi && dump_lo < max_addr) {
        for (uint64_t addr = dump_lo; addr < dump_hi && addr < max_addr; addr += PAGE_SIZE) {
            uint64_t idx = addr / PAGE_SIZE;
            if (idx < total_frames && !TestFrame(idx)) {
                SetFrame(idx);
                used_frames++;
            }
        }
    }

    for (uint64_t addr = kern_start_phys & ~(PAGE_SIZE - 1);
         addr < kern_end_phys; addr += PAGE_SIZE) {
        uint64_t idx = addr / PAGE_SIZE;
        if (idx < total_frames && !TestFrame(idx)) {
            SetFrame(idx);
            used_frames++;
        }
    }

    // a kernel linked high leaves 1 MiB to kernel_start free for a fixed-address user
    // image, and the pmm must not hand out frames it overlays. above 2 gb the window
    // is 447 mb, but below it keeps only 64 mb.
    if (win_hi) {
        SerialLogger::Log("[pmm] user image window 1 mb..0x");
        SerialLogger::LogHex64(win_hi);
        SerialLogger::Log(" virtual only, demand-backed after boot\r\n");
        g_image_lo = 0x100000;
        g_image_hi = win_hi;
        g_image_full_hi = win_hi;   // virtual capacity for Release/TryReserve
        for (uint64_t addr = 0x100000; addr < win_hi; addr += PAGE_SIZE) {
            uint64_t idx = addr / PAGE_SIZE;
            if (idx < total_frames && !TestFrame(idx)) {
                SetFrame(idx);
                used_frames++;
                win_ram_set(addr);   // free ram taken by the window, see g_win_ram
            }
        }
    }

    // same trap for the fixed main stack of every user process (8 mb below
    // 0x40200000): a kernel write to these frames through the identity map lands on
    // the running process's stack instead. firefox's stack was zeroed this way, and
    // once the kernel's own data reached this range every new process died at start.
    // the overlay table also covers ld-kurono's trampoline page at 24 gb.
    for (int w = 0; w < OVERLAY_COUNT; w++) {
        for (uint64_t addr = g_overlay[w].lo; addr < g_overlay[w].hi; addr += PAGE_SIZE) {
            uint64_t idx = addr / PAGE_SIZE;
            if (idx < total_frames && !TestFrame(idx)) {
                SetFrame(idx);
                used_frames++;
                ov_own_set(addr);   // free ram the overlay took, see g_ov_own
            }
        }
    }

    uint64_t bm_start = (uint64_t)bitmap;
    uint64_t bm_end   = bm_start + bitmap_bytes;
    uint64_t refs_start = (uint64_t)refs;
    uint64_t refs_end = refs_start + refs_bytes;
    for (uint64_t addr = bm_start & ~(PAGE_SIZE - 1);
         addr < bm_end; addr += PAGE_SIZE) {
        uint64_t idx = addr / PAGE_SIZE;
        if (idx < total_frames && !TestFrame(idx)) {
            SetFrame(idx);
            used_frames++;
        }
    }
    // reservation extended past refs to cover the mapped bit array too.
    uint64_t meta_end = (uint64_t)mapped_bits + mapped_bytes;
    for (uint64_t addr = refs_start & ~(PAGE_SIZE - 1);
         addr < meta_end; addr += PAGE_SIZE) {
        uint64_t idx = addr / PAGE_SIZE;
        if (idx < total_frames && !TestFrame(idx)) {
            SetFrame(idx);
            used_frames++;
        }
    }

    if (have_fb) {
        g_fb_reserved_bytes = (fb_end - fb_base + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        g_fb_lo = fb_base;
        g_fb_hi = (fb_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        for (uint64_t addr = fb_base; addr < fb_end; addr += PAGE_SIZE) {
            uint64_t idx = addr / PAGE_SIZE;
            if (idx < total_frames && !TestFrame(idx)) {
                SetFrame(idx);
                used_frames++;
            }
        }
    }

    for (uint64_t idx = 0; idx < total_frames; idx++) {
        refs[idx] = TestFrame(idx) ? 1 : 0;
    }

    // next-fit starts after the metadata when it sits after the kernel (as
    // always); a relocated metadata block starts the search after the kernel
    // instead, so early single-frame allocations stay low like before.
    uint64_t allocator_end = refs_end > bm_end ? refs_end : bm_end;
    search_hint = relocated ? first / PAGE_SIZE
                            : (allocator_end + PAGE_SIZE - 1) / PAGE_SIZE;

    SerialLogger::Log("PMM: Total=");
    SerialLogger::LogHex(total_frames);
    SerialLogger::Log(" Used=");
    SerialLogger::LogHex(used_frames);
    SerialLogger::Log(" Free=");
    SerialLogger::LogHex(total_frames - used_frames);
    SerialLogger::Log(" Usable=");
    SerialLogger::LogDec((uint32_t)(usable_frames * PAGE_SIZE / (1024 * 1024)));
    SerialLogger::Log("MB\r\n");
    if (g_ramwin_n) PMM::RamWindowAudit("init");

    if (total_frames > LEGACY_CAP_BYTES / PAGE_SIZE) g_hi_first = LEGACY_CAP_BYTES / PAGE_SIZE;

    // the census tag array (4 bytes a frame) comes from the pmm itself, after the
    // reservations above. frames handed out before this point stay untagged.
    if (g_census_req) {
        uint64_t bytes = total_frames * sizeof(uint32_t);
        uint64_t phys = AllocContiguous((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
        if (phys) {
            g_site = (uint32_t*)PMM::PhysToVirt(phys);   // zeroed by AllocContiguous
            SerialLogger::Log("[memcensus] site tags on, kb=");
            SerialLogger::LogDec((uint32_t)(bytes >> 10));
            SerialLogger::Log("\r\n");
        } else {
            SerialLogger::Log("[memcensus] site tags: allocation failed, census off\r\n");
        }
    }

    // the self-test patterns every free frame. on an mb2 boot (grub multiboot2,
    // the efi loader, every test rig) the boot info was copied into the kernel
    // first; on an mb1 boot loader modules sit in unreserved ram and would be
    // overwritten, so use it with multiboot2 only.
    if (g_pmm_selftest) pmm_self_test();

    // the highest free run of 256 mb (or 128, 64) below 4 gb is kept, see LOW_LIMIT. a small
    // machine has nothing above 4 gb and keeps nothing.
    const uint64_t low_q = LOW_LIMIT / PAGE_SIZE / 64;
    if (!g_lowkeep_off && total_frames / 64 > low_q) {
        for (uint64_t mb = 256; mb >= 64 && !g_keep_qhi; mb /= 2) {
            const uint64_t need = (mb << 20) / PAGE_SIZE / 64;
            uint64_t run = 0;
            for (uint64_t q = low_q; q-- > 0; ) {
                const bool win = g_image_full_hi && q >= window_qword_lo() && q < window_qword_hi();
                run = (bitmap[q] == 0 && !win && !overlay_word(q)) ? run + 1 : 0;
                if (run < need) continue;
                g_keep_qlo = q; g_keep_qhi = q + need;
                SerialLogger::Log("[pmm] kept for 32 bit cards: "); SerialLogger::LogDec((int)mb);
                SerialLogger::Log(" mb at "); SerialLogger::LogHex64(q * 64 * PAGE_SIZE); SerialLogger::Log("\r\n");
                break;
            }
        }
        if (!g_keep_qhi) SerialLogger::Log("[pmm] no free run of 64 mb below 4 gb to keep for 32 bit cards\r\n");
    }

    // test knob: start the single-frame next-fit search at the old 16 gb cap so
    // page tables, user pages and small kernel allocations come from the newly
    // managed range first. contiguous allocations stay first-fit from 0.
    const uint64_t high_from = g_pmm_high_from ? g_pmm_high_from : LEGACY_CAP_BYTES;
    if (g_pmm_high_first && total_frames > high_from / PAGE_SIZE) {
        search_hint = high_from / PAGE_SIZE;
        g_pmm_high_floor = search_hint;
        SerialLogger::Log("[pmm] kurono.pmmhigh: single-frame allocations start at "); SerialLogger::LogDec((int)(high_from >> 30)); SerialLogger::Log(" gb\r\n");
    }
}

void PMM::PreferHigh() {
    PmmIrqGuard _g;
    const uint64_t low_q = LOW_LIMIT / PAGE_SIZE / 64;
    if (g_lowkeep_off || g_high_q || g_imgwin_first || total_frames / 64 <= low_q) return;
    g_high_q = low_q;
    if (g_pmm_high_floor < low_q * 64) g_pmm_high_floor = low_q * 64;
    if (search_hint < low_q * 64) search_hint = low_q * 64;
}

void PMM::LowMemory(uint32_t* free_kb, uint32_t* kept_free_kb, uint32_t* run_kb) {
    // unlocked, for a log line: a count that is off by a few pages does no harm
    uint64_t n = 0, k = 0, run = 0, best = 0;
    for (uint64_t q = 0; q < LOW_LIMIT / PAGE_SIZE / 64 && q < bitmap_size; q++) {
        const uint64_t c = 64 - (uint64_t)__builtin_popcountll(bitmap[q]);
        n += c;
        if (low_kept(q)) k += c;
        run = c == 64 ? run + 64 : 0;
        if (run > best) best = run;
    }
    if (free_kb) *free_kb = (uint32_t)(n * 4);
    if (kept_free_kb) *kept_free_kb = (uint32_t)(k * 4);
    if (run_kb) *run_kb = (uint32_t)(best * 4);
}

// walks the whole frame bitmap and counts free frames inside and outside the windows. outside must be
// 0: a free frame is the only kind an allocator can hand out. logs one [ramwin] line, returns the
// outside count (0 when no window is set).
bool PMM::RamWindow0(uint64_t* base, uint64_t* end) {
    if (!g_ramwin_n) { if (base) *base = 0; if (end) *end = 0; return false; }
    if (base) *base = g_ramwin_lo[0];
    if (end)  *end  = g_ramwin_hi[0];
    return true;
}

uint64_t PMM::RamWindowAudit(const char* tag) {
    if (!g_ramwin_n) return 0;
    uint64_t total = PMM::GetTotalFrameCount();
    uint64_t qn = PMM::GetBitmapQwords();
    uint64_t free_in = 0, free_out = 0, first_out = 0, used_out = 0;
    for (uint64_t qi = 0; qi < qn; qi++) {
        uint64_t q = ~PMM::GetBitmapQword(qi);   // 1 = free
        // used frames outside the windows: every one of them was reserved in
        // Init, so the count must never change after it
        for (int b = 0; b < 64; b++) {
            uint64_t idx = qi * 64 + (uint64_t)b;
            if (idx >= total) break;
            if (!(q & (1ULL << b)) && !ramwin_in(idx * PAGE_SIZE)) used_out++;
        }
        while (q) {
            int b = __builtin_ctzll(q);
            q &= q - 1;
            uint64_t idx = qi * 64 + (uint64_t)b;
            if (idx >= total) break;
            uint64_t pa = idx * PAGE_SIZE;
            if (ramwin_in(pa)) free_in++;
            else { if (!free_out) first_out = pa; free_out++; }
        }
    }
    SerialLogger::Log("[ramwin] audit ");
    SerialLogger::Log(tag ? tag : "?");
    SerialLogger::Log(": free in window ");
    SerialLogger::LogDec((uint32_t)(free_in >> 8));
    SerialLogger::Log(" MB, free outside ");
    SerialLogger::LogDec((uint32_t)free_out);
    SerialLogger::Log(" frames");
    if (free_out) { SerialLogger::Log(" (first "); SerialLogger::LogHex64(first_out); SerialLogger::Log(")"); }
    static uint64_t s_used_out_init = ~0ULL;
    if (s_used_out_init == ~0ULL) s_used_out_init = used_out;
    bool used_same = used_out == s_used_out_init;
    SerialLogger::Log(", used outside ");
    SerialLogger::LogDec((uint32_t)used_out);
    SerialLogger::Log(used_same ? " (same as init)" : " (CHANGED since init)");
    SerialLogger::Log(", refused frees ");
    SerialLogger::LogDec((uint32_t)g_ramwin_refused);
    bool ok = !free_out && used_same;
    SerialLogger::Log(ok ? " OK\r\n" : " FAIL\r\n");
    return ok ? 0 : (free_out ? free_out : 1);
}
