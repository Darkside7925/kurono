#include "timer.h"
#include "serial.h"
#include "../system/logging.h"
#include "../kernel/heap.h"
#include "../proc/smp.h"   // per-cpu line buffers for cross-core logging

static bool g_serial_quiet = false;

void SerialLogger::SetQuiet(bool quiet) { g_serial_quiet = quiet; }
bool SerialLogger::IsQuiet() { return g_serial_quiet; }

// helper: read byte from i/o port
static inline uint8_t inb(uint16_t port) {
    uint8_t val;
    __asm__ __volatile__("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

// wait for transmit holding register empty (thre) bit in lsr
// a test guest's log goes into memory it shares with the kurono outside instead of
// letter by letter through a port (system/workagent.cpp). off everywhere else.
static char* volatile              g_wire = nullptr;
static uint32_t                    g_wire_n = 0;
static volatile uint32_t*          g_wire_head = nullptr;
static const volatile uint32_t*    g_wire_tail = nullptr;
void SerialLogger::SetWire(char* ring, uint32_t size, volatile uint32_t* head, const volatile uint32_t* tail) {
    g_wire = nullptr;
    g_wire_n = size; g_wire_head = head; g_wire_tail = tail;
    __atomic_store_n(&g_wire, ring, __ATOMIC_RELEASE);
}
static inline bool wire_put(uint8_t v) {
    char* w = g_wire;
    if (!w) return false;
    const uint32_t h = *g_wire_head;
    for (int t = 0; h - __atomic_load_n(g_wire_tail, __ATOMIC_ACQUIRE) >= g_wire_n; t++) {
        if (t > 2000000) return true;            // nobody reads: the letter is lost, the machine goes on
        __asm__ __volatile__("pause" ::: "memory");
    }
    w[h & (g_wire_n - 1)] = (char)v;
    __atomic_store_n(g_wire_head, h + 1, __ATOMIC_RELEASE);
    return true;
}
static inline void wait_tx_ready() {
    if (g_wire) return;
    // lsr = com1_base + 5 = 0x3fd, bit 5 = thre
    while ((inb(0x3F8 + 5) & 0x20) == 0) {
        // spin
    }
}

void SerialLogger::Init() {
    outb(0x3F8 + 1, 0x00);   // disable all interrupts
    outb(0x3F8 + 3, 0x80);   // enable dlab (set baud rate divisor)
    outb(0x3F8 + 0, 0x01);   // set divisor to 1 (115200 baud) lo byte
    outb(0x3F8 + 1, 0x00);   //   hi byte
    outb(0x3F8 + 3, 0x03);   // 8 bits, no parity, one stop bit
    outb(0x3F8 + 2, 0xC7);   // enable fifo, clear, 14-byte threshold
    outb(0x3F8 + 4, 0x0B);   // irqs enabled, rts/dsr set

    // self-test: verify uart exists by reading back lsr
    // if lsr reads 0xff, there's no uart - don't hang later
    uint8_t lsr = inb(0x3F8 + 5);
    if (lsr == 0xFF) {
        // no uart present, so serial output is marked unavailable.
    }
}

// smp: with multiple cores logging concurrently, raw per-char writes interleave
// into unreadable soup (the '[apr]' line came out as 'aLpirn]'). each cpu now
// accumulates into its own line buffer and flushes WHOLE LINES to the uart under
// a cross-core lock. the lock is only held for a completed line's transmit;
// same-cpu reentry (an exception logging mid-log) just flushes directly.
static volatile uint32_t g_ser_lock_word  = 0;
static volatile int      g_ser_lock_owner = -1;
static char              g_ser_linebuf[SMP_MAX_CPUS][512];
static int               g_ser_linelen[SMP_MAX_CPUS] = {};

static inline void serial_outb(uint16_t port, uint8_t val) {
    if (wire_put(val)) return;
    __asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}

// monotonic boot-ms source for the line timestamps, wired by the kernel once
// the scheduler clock runs (lines print without a stamp until then). kept as
// a function pointer so serial.cpp needs no scheduler include.
static uint64_t (*g_ser_now_ms)() = nullptr;
void SerialLogger::SetTimestampSource(uint64_t (*now_ms)()) { g_ser_now_ms = now_ms; }

// captures completed boot log lines in a linear buffer for machines without a serial
// port. 256 kb by default; kurono.serlog=big makes it 4 mb for a full session.
static const uint32_t SER_CAP_SMALL = 256u * 1024u;
static const uint32_t SER_CAP_BIG   = 4u * 1024u * 1024u;
static char              g_ser_cap_small[SER_CAP_SMALL];
static char*             g_ser_cap = g_ser_cap_small;
static uint32_t          g_ser_cap_size = SER_CAP_SMALL;
static volatile uint32_t g_ser_cap_len = 0;

// session stream: every captured byte also gets a running stream offset, and
// once EnableStreamRing has run it lands in a power-of-two ring too, so the
// disk log can follow a whole session instead of stopping where the linear
// buffer above fills. same writers as the linear buffer (serial lock or
// panic-raw), so plain stores plus one release store of the total.
static char*             g_ser_ring = nullptr;
static uint32_t          g_ser_ring_size = 0;
static volatile uint64_t g_ser_total = 0;

static void ser_cap_put(const char* p, int n) {
    uint32_t l = g_ser_cap_len;
    for (int i = 0; i < n && l < g_ser_cap_size; i++) g_ser_cap[l++] = p[i];
    __atomic_store_n(&g_ser_cap_len, l, __ATOMIC_RELEASE);
    uint64_t t = g_ser_total;
    char* r = g_ser_ring;
    if (r) {
        uint32_t m = g_ser_ring_size - 1;
        for (int i = 0; i < n; i++) r[(uint32_t)(t + (uint64_t)i) & m] = p[i];
    }
    __atomic_store_n(&g_ser_total, t + (uint64_t)(n > 0 ? n : 0), __ATOMIC_RELEASE);
}

// opt-in big capture (kurono.serlog=big). copies what was captured so far so
// the log stays continuous. failure just leaves the small ring in place.
void SerialLogger::SetBigCapture(bool big) {
    if (!big || g_ser_cap != g_ser_cap_small) return;
    char* b = (char*)KernelHeap::Alloc(SER_CAP_BIG);
    if (!b) return;
    uint32_t n = __atomic_load_n(&g_ser_cap_len, __ATOMIC_ACQUIRE);
    if (n > SER_CAP_BIG) n = SER_CAP_BIG;
    for (uint32_t i = 0; i < n; i++) b[i] = g_ser_cap_small[i];
    __atomic_store_n(&g_ser_cap_len, n, __ATOMIC_RELEASE);
    g_ser_cap = b;
    g_ser_cap_size = SER_CAP_BIG;
}

// called after each completed line, outside the serial lock. disklog uses it
// during early boot to put every line on disk the moment it is printed, so a
// hard freeze still leaves the log current up to the line before it.
static void (*volatile g_ser_line_hook)() = nullptr;
void SerialLogger::SetLineHook(void (*hook)()) { g_ser_line_hook = hook; }
// kurono.bootdebug=1: every line on the screen too, before the disk hook writes it
static void (*volatile g_ser_screen_hook)() = nullptr;
void SerialLogger::SetScreenHook(void (*hook)()) { g_ser_screen_hook = hook; }

const char* SerialLogger::CaptureData() { return g_ser_cap; }

// allocate the session ring and seed it from the linear capture, under the
// serial lock so no line lands half in each. bytes the linear buffer already
// dropped (it filled before this ran) stay zero in the ring.
bool SerialLogger::EnableStreamRing(uint32_t bytes) {
    if (g_ser_ring) return true;
    if (bytes < 65536u || (bytes & (bytes - 1)) != 0) return false;
    char* r = (char*)KernelHeap::Alloc(bytes);
    if (!r) return false;
    for (uint32_t i = 0; i < bytes; i++) r[i] = 0;
    uint32_t me = SMP::CpuIndex();
    if (me >= SMP_MAX_CPUS) me = 0;
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_ser_lock_word, &expected, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        do { __asm__ __volatile__("pause" ::: "memory"); }
        while (__atomic_load_n(&g_ser_lock_word, __ATOMIC_RELAXED) != 0);
    }
    g_ser_lock_owner = (int)me;   // a log line from an irq here takes the nested path
    uint64_t t = g_ser_total;
    uint32_t l = g_ser_cap_len;
    // linear byte i is stream byte i; keep the newest ring-full of them
    uint32_t from = (l > bytes) ? l - bytes : 0;
    for (uint32_t i = from; i < l && (uint64_t)i < t; i++) r[i & (bytes - 1)] = g_ser_cap[i];
    g_ser_ring_size = bytes;
    __atomic_store_n(&g_ser_ring, r, __ATOMIC_RELEASE);
    g_ser_lock_owner = -1;
    __atomic_store_n(&g_ser_lock_word, 0u, __ATOMIC_RELEASE);
    return true;
}
uint64_t SerialLogger::StreamTotal() { return __atomic_load_n(&g_ser_total, __ATOMIC_ACQUIRE); }
uint32_t SerialLogger::StreamRingSize() { return g_ser_ring_size; }

// copy stream bytes [from, from+n) out. returns how many are still valid:
// from the ring when there is one (0 when the writers already lapped it, so
// the caller skips ahead), else from the linear buffer. the lap check runs
// AFTER the copy, so a byte overwritten mid-copy is never reported.
uint32_t SerialLogger::StreamRead(uint64_t from, char* dst, uint32_t n) {
    uint64_t t = __atomic_load_n(&g_ser_total, __ATOMIC_ACQUIRE);
    if (from >= t) return 0;
    if ((uint64_t)n > t - from) n = (uint32_t)(t - from);
    char* r = __atomic_load_n(&g_ser_ring, __ATOMIC_ACQUIRE);
    if (!r) {
        uint32_t l = __atomic_load_n(&g_ser_cap_len, __ATOMIC_ACQUIRE);
        if (from >= l) return 0;
        if ((uint64_t)n > l - from) n = (uint32_t)(l - from);
        for (uint32_t i = 0; i < n; i++) dst[i] = g_ser_cap[from + i];
        return n;
    }
    uint32_t sz = g_ser_ring_size, m = sz - 1;
    if (t - from > sz) return 0;
    for (uint32_t i = 0; i < n; i++) dst[i] = r[(uint32_t)(from + i) & m];
    uint64_t t2 = __atomic_load_n(&g_ser_total, __ATOMIC_ACQUIRE);
    if (t2 - from > sz) return 0;
    return n;
}
uint32_t SerialLogger::CaptureLen() { return __atomic_load_n(&g_ser_cap_len, __ATOMIC_ACQUIRE); }
uint32_t SerialLogger::CaptureCap() { return g_ser_cap_size; }

static volatile uint64_t g_ser_flush_lines = 0, g_ser_flush_ticks = 0;   // FlushStats
static inline uint64_t ser_tsc() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
void SerialLogger::FlushStats(uint64_t* lines, uint64_t* ticks) {
    if (lines) *lines = __atomic_load_n(&g_ser_flush_lines, __ATOMIC_RELAXED);
    if (ticks) *ticks = __atomic_load_n(&g_ser_flush_ticks, __ATOMIC_RELAXED);
}

// the uart ring. a cpu holding the big syscall lock only appends, so the lock is never
// held across slow serial writes, and other writers or idle cpus drain the bytes.
// kurono.serdefer=0 turns it off.
static const uint32_t     SER_URING = 1u << 20;
static char               g_uring[SER_URING];
static volatile uint64_t  g_uring_head = 0;   // bytes appended (serial lock)
static volatile uint64_t  g_uring_tail = 0;   // bytes sent (uart lock)
static volatile uint32_t  g_uart_lock = 0;   // 0 free, else holder cpu + 1
static volatile uint64_t  g_uring_dropped = 0;   // uart copies dropped, ring full
static bool (*volatile    g_ser_defer_pred)() = nullptr;
static bool               g_ser_defer_on = true;
static bool (*volatile    g_ser_desk_pred)() = nullptr;     // see SetDesktopHook
static bool               g_ser_desk_wire = false;
static volatile uint64_t  g_ser_desk_ticks = 0, g_ser_desk_worst = 0;   // written by that one cpu
static volatile uint32_t  g_ser_desk_lines = 0;
void SerialLogger::SetDesktopHook(bool (*pred)(), bool wire) { g_ser_desk_wire = wire; g_ser_desk_pred = pred; }
static inline bool ser_on_desktop() { bool (*p)() = g_ser_desk_pred; return p && p(); }
static inline bool ser_no_wire() { return !g_ser_desk_wire && ser_on_desktop(); }
void SerialLogger::TakeDesktopCost(uint64_t* ticks, uint64_t* worst, uint32_t* lines) {
    if (ticks) *ticks = g_ser_desk_ticks;
    if (worst) *worst = g_ser_desk_worst;
    if (lines) *lines = g_ser_desk_lines;
    g_ser_desk_ticks = 0; g_ser_desk_worst = 0; g_ser_desk_lines = 0;
}
void SerialLogger::SetDeferHook(bool (*pred)()) { g_ser_defer_pred = pred; }
void SerialLogger::SetDeferEnabled(bool on) { g_ser_defer_on = on; }
static inline uint32_t ser_cpu1() { uint32_t c = SMP::CpuIndex(); return (c >= SMP_MAX_CPUS ? 0 : c) + 1u; }
static inline bool uart_trylock() {
    uint32_t e = 0;
    return __atomic_compare_exchange_n(&g_uart_lock, &e, ser_cpu1(), false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void uart_unlock() { __atomic_store_n(&g_uart_lock, 0u, __ATOMIC_RELEASE); }
// send ring bytes up to `upto` (absolute offset) or `budget` bytes. caller holds the uart lock.
static inline void uring_send_locked(uint64_t upto, uint64_t budget) {
    uint64_t t = g_uring_tail;
    uint64_t h = __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE);
    if (upto > h) upto = h;
    while (t < upto && budget--) {
        wait_tx_ready();
        serial_outb(0x3F8, (uint8_t)g_uring[t & (SER_URING - 1)]);
        t++;
    }
    __atomic_store_n(&g_uring_tail, t, __ATOMIC_RELEASE);
}
// trylock and send at most `budget` bytes of the backlog.
static void uring_try_send(uint64_t budget) {
    if (__atomic_load_n(&g_uring_tail, __ATOMIC_ACQUIRE) >= __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE)) return;
    if (!uart_trylock()) return;
    // a uart (or an emulated one on a busy host) can take 100 ms for a few hundred bytes,
    // and the caller's cpu stood still for it. at most 2 ms here: the ticks and the idle
    // cpus send the rest, the whole text is in the capture already.
    const uint64_t end = ser_tsc() + 2u * Timer::TscPerMs();
    for (uint64_t left = budget; left;) {
        const uint64_t piece = left < 16u ? left : 16u;
        const uint64_t before = g_uring_tail;
        uring_send_locked(~0ull, piece);
        if (g_uring_tail == before || ser_tsc() >= end) break;
        left -= piece;
    }
    uart_unlock();
}
// append under the serial lock. never waits for the uart: a full ring drops the
// uart copy of the byte (it is in the capture already).
static inline void uring_put(const char* p, int n) {
    uint64_t h = g_uring_head;
    for (int i = 0; i < n; i++) {
        if (h - __atomic_load_n(&g_uring_tail, __ATOMIC_ACQUIRE) >= SER_URING) {
            __atomic_add_fetch(&g_uring_dropped, (uint64_t)(n - i), __ATOMIC_RELAXED);
            break;
        }
        g_uring[h & (SER_URING - 1)] = p[i];
        h++;
    }
    __atomic_store_n(&g_uring_head, h, __ATOMIC_RELEASE);
}
uint64_t SerialLogger::UartDropped() { return g_uring_dropped; }
static volatile bool g_ser_others_stuck = false;
void SerialLogger::TestOthersStuck(bool on) { g_ser_others_stuck = on; }
// ap timer tick: when the backlog has not moved for 3 ticks (no idle ap is
// draining: every cpu busy, or a hang with interrupts on), send 256 bytes from
// here, never while this cpu holds kls. keeps the serial file current up to a
// wedge instead of losing its last lines in the ring.
static volatile uint64_t g_tick_seen_tail = 0;
static volatile uint32_t g_tick_stuck = 0;
void SerialLogger::TickDrain() {
    if (ser_no_wire()) {
        // the desktop's cpu leaves it to the others' ticks (10 ms each). when nothing went out
        // for 50 ms they are all stuck or stopped: then it sends, so a hang is on the wire.
        static uint64_t s_tail = 0, s_since = 0;
        const uint64_t t = __atomic_load_n(&g_uring_tail, __ATOMIC_ACQUIRE), now = ser_tsc();
        if (t != s_tail || t >= __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE)) { s_tail = t; s_since = now; return; }
        if (now - s_since >= 50u * Timer::TscPerMs()) uring_try_send(256);
        return;
    }
    if (g_ser_others_stuck) return;
    uint64_t t = __atomic_load_n(&g_uring_tail, __ATOMIC_ACQUIRE);
    if (t >= __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE)) { g_tick_stuck = 0; return; }
    if (t != g_tick_seen_tail) { g_tick_seen_tail = t; g_tick_stuck = 0; return; }
    if (++g_tick_stuck < 3) return;
    bool (*pred)() = g_ser_defer_pred;
    if (pred && pred()) return;
    uring_try_send(256);
}
// reboot / power off: put the backlog on the wire, bounded (~2 s).
void SerialLogger::FlushAll() {
    uint64_t until = 0;
    for (uint64_t spins = 0; spins < 200000000ull; spins++) {
        if (__atomic_load_n(&g_uring_tail, __ATOMIC_ACQUIRE) >= __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE)) return;
        if (uart_trylock()) { uring_send_locked(~0ull, ~0ull); uart_unlock(); return; }
        __asm__ __volatile__("pause" ::: "memory");
        (void)until;
    }
}
// an idle ap (smp.cpp dispatch loop, once per ms): send some of the backlog if
// the uart is free. not called at the kls release: draining there kept an exiting
// task on its cpu ~10 ms longer, and a parent's reap in that window leaked the
// child's address space (scheduler.cpp [asguard], 280 per 140 s of churn).
void SerialLogger::FlushDeferred() {
    if (g_ser_others_stuck) return;
    if (__atomic_load_n(&g_uring_tail, __ATOMIC_ACQUIRE) >= __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE)) return;
    bool (*pred)() = g_ser_defer_pred;
    if (pred && pred()) return;   // a relax that still holds a recursive level
    uint64_t t0 = ser_tsc();
    uring_try_send(512);
    __atomic_add_fetch(&g_ser_flush_ticks, ser_tsc() - t0, __ATOMIC_RELAXED);
}

static void serial_flush_line(uint32_t cpu) {
    int n = g_ser_linelen[cpu];
    if (n <= 0) return;
    uint64_t fl_t0 = ser_tsc();
    int me = (int)cpu;
    bool nested = (g_ser_lock_owner == me);
    // ring: every non-nested line once enabled; defer: this cpu holds kls, so it
    // only appends
    bool (*pred)() = g_ser_defer_pred;
    // an interrupt that logs on a cpu in the middle of a drain only appends too. it used to
    // write its line directly, under the serial lock: every other cpu's line, the desktop's
    // too, waited for the wire.
    bool ring = g_ser_defer_on && !nested && pred && SMP::CpuCount() > 1;
    bool defer = ring && (__atomic_load_n(&g_uart_lock, __ATOMIC_RELAXED) == cpu + 1u || pred() || ser_no_wire());
    if (!nested) {
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&g_ser_lock_word, &expected, 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
            do { __asm__ __volatile__("pause" ::: "memory"); }
            while (__atomic_load_n(&g_ser_lock_word, __ATOMIC_RELAXED) != 0);
        }
        g_ser_lock_owner = me;
    }
    // per-line boot-ms timestamp prefix "[NNNNNN] " - turns every existing
    // probe line into a startup-profiling data point for ~10 extra chars.
    if (g_ser_now_ms) {
        uint64_t ms = g_ser_now_ms();
        char digits[12]; int nd = 0;
        if (ms == 0) digits[nd++] = '0';
        while (ms > 0 && nd < 12) { digits[nd++] = (char)('0' + (ms % 10)); ms /= 10; }
        char stamp[16]; int sp = 0;
        stamp[sp++] = '[';
        for (int k = nd; k > 0; k--) stamp[sp++] = digits[k - 1];
        stamp[sp++] = ']'; stamp[sp++] = ' ';
        ser_cap_put(stamp, sp);
        if (ring) uring_put(stamp, sp);
        else {
            wait_tx_ready(); serial_outb(0x3F8, '[');
            while (nd > 0) { wait_tx_ready(); serial_outb(0x3F8, (uint8_t)digits[--nd]); }
            wait_tx_ready(); serial_outb(0x3F8, ']');
            wait_tx_ready(); serial_outb(0x3F8, ' ');
        }
    }
    ser_cap_put(g_ser_linebuf[cpu], n);
    if (ring) uring_put(g_ser_linebuf[cpu], n);
    else {
        for (int i = 0; i < n; i++) {
            wait_tx_ready();
            serial_outb(0x3F8, (uint8_t)g_ser_linebuf[cpu][i]);
        }
    }
    if (!nested) {
        g_ser_lock_owner = -1;
        __atomic_store_n(&g_ser_lock_word, 0u, __ATOMIC_RELEASE);
    }
    // outside the big lock: pay for about this line's bytes (trylock, never a
    // wait); idle aps send the rest.
    if (ring && !defer) uring_try_send((uint64_t)n + 256u);
    g_ser_linelen[cpu] = 0;
    __atomic_add_fetch(&g_ser_flush_lines, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_ser_flush_ticks, ser_tsc() - fl_t0, __ATOMIC_RELAXED);
    if (!nested && ser_on_desktop()) {
        const uint64_t dt = ser_tsc() - fl_t0;
        g_ser_desk_ticks += dt; g_ser_desk_lines++;
        if (dt > g_ser_desk_worst) g_ser_desk_worst = dt;
    }
    void (*screen)() = g_ser_screen_hook;
    if (screen) screen();
    void (*hook)() = g_ser_line_hook;
    if (hook && !nested && cpu == 0) hook();
}

// panic-raw mode (see serial.h): direct uart writes, no locks/buffers/mirror.
static volatile bool g_ser_panic_raw = false;
void SerialLogger::SetPanicRaw(bool on) {
    // a fatal dump: put the unsent ring bytes on the wire first (they are already
    // in the capture), bounded tx wait, no lock.
    // the fault dumps call this on a live system too: take the uart lock with a
    // bounded try, send at most the last 8 KB (the capture has all of it), and
    // move the tail only under the lock.
    if (on && !g_ser_panic_raw && __atomic_load_n(&g_uart_lock, __ATOMIC_RELAXED) != ser_cpu1()) {
        bool sent = false;
        for (int k = 0; k < 2000000 && !sent; k++) {
            if (uart_trylock()) {
                uint64_t h = __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE);
                if (h - g_uring_tail > 8192) {
                    __atomic_add_fetch(&g_uring_dropped, h - 8192 - g_uring_tail, __ATOMIC_RELAXED);
                    __atomic_store_n(&g_uring_tail, h - 8192, __ATOMIC_RELEASE);
                }
                uring_send_locked(h, ~0ull);
                uart_unlock();
                sent = true;
            }
            __asm__ __volatile__("pause" ::: "memory");
        }
        // the cpu that held the wire stopped in the middle: its last 2 KB go out anyway, some
        // bytes may come twice.
        if (!sent) {
            const uint64_t h = __atomic_load_n(&g_uring_head, __ATOMIC_ACQUIRE), t = g_uring_tail;
            for (uint64_t p = h - t > 2048 ? h - 2048 : t; p < h; p++) {
                for (int k = 0; k < 100000; k++) if (g_wire || (inb(0x3F8 + 5) & 0x20)) break;
                serial_outb(0x3F8, (uint8_t)g_uring[p & (SER_URING - 1)]);
            }
        }
    }
    g_ser_panic_raw = on;
}

void SerialLogger::Log(const char* s) {
    const char* start = s;
    if (g_ser_panic_raw) {
        // fatal-dump path: straight to the wire, BOUNDED tx wait, touch no
        // shared state at all - never block on another core's lock.
        // the capture append is lock-free on purpose: a racing core can at
        // worst garble a few bytes of a dump that would otherwise be lost.
        { int n = 0; while (s[n]) n++; ser_cap_put(s, n); }
        while (*s) {
            for (int t = 0; t < 100000; t++) {
                if (g_wire || (inb(0x3F8 + 5) & 0x20)) break;
            }
            serial_outb(0x3F8, (uint8_t)*s++);
        }
        return;
    }
    if (!g_serial_quiet) {
        uint32_t cpu = SMP::CpuIndex();
        if (cpu >= SMP_MAX_CPUS) cpu = 0;
        while (*s) {
            char c = *s++;
            g_ser_linebuf[cpu][g_ser_linelen[cpu]++] = c;
            if (c == '\n' || g_ser_linelen[cpu] >= (int)sizeof(g_ser_linebuf[cpu])) {
                serial_flush_line(cpu);
            }
        }
    }
    // always mirror to runtime log so the in-kernel viewer is complete
    RuntimeLog::MirrorSerial(start);
}

void SerialLogger::LogHex(uint32_t n) {
    const char* hex = "0123456789ABCDEF";
    char buf[11] = "0x00000000";
    for (int i = 9; i >= 2; i--) {
        buf[i] = hex[n & 0xF];
        n >>= 4;
    }
    Log(buf);
}

void SerialLogger::LogHex64(uint64_t n) {
    // prints full 16-digit hex, because the shorter helper truncated 64-bit addresses. the
    // digit table is initialised byte by byte on purpose: a string literal emitted an sse
    // move that faulted on the misaligned interrupt stack.
    const char* hex = "0123456789ABCDEF";
    char buf[19];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 17; i >= 2; i--) {
        buf[i] = (char)hex[n & 0xF];
        n >>= 4;
    }
    buf[18] = 0;
    Log(buf);
}

void SerialLogger::LogDec(int n) {
    char buf[12];
    int i = 0;
    bool neg = false;
    if (n == 0) {
        Log("0");
        return;
    }
    if (n < 0) {
        neg = true;
        n = -n;
    }
    while (n > 0 && i < 11) {
        buf[i++] = (n % 10) + '0';
        n /= 10;
    }
    if (neg && i < 11) buf[i++] = '-';
    char out[12];
    int o = 0;
    while (i > 0 && o < 11) out[o++] = buf[--i];
    out[o] = 0;
    Log(out);
}

void SerialLogger::outb(uint16_t port, uint8_t val) {
    __asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}
