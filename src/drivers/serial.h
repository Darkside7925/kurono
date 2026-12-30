#pragma once
#include "../kernel/types.h"

class SerialLogger {
public:
    static void Init();
    static void Log(const char* s);
    static void LogHex(uint32_t n);
    static void LogHex64(uint64_t n);   // full-width - LogHex silently truncated 64-bit addrs
    static void LogDec(int n);

    // quiet mode: suppresses all Log/LogHex/LogDec output to COM1.
    // RuntimeLog mirroring is unaffected so the in-kernel `kurono log`
    // viewer still gets every line. honoured automatically when the
    // multiboot cmdline contains the token "quiet".
    // the log of a test guest: a ring in shared memory instead of com1
    static void SetWire(char* ring, uint32_t size, volatile uint32_t* head, const volatile uint32_t* tail);
    static void SetQuiet(bool quiet);
    static bool IsQuiet();

    // panic-raw mode makes the log helpers write straight to the uart with bounded waits
    // and no locks or buffers, so a fatal fault report cannot block on a wedged core.
    static void SetPanicRaw(bool on);

    // per-line boot-ms timestamps: every flushed serial line gets a
    // "[NNNNNN] " prefix once a monotonic clock source is registered
    // (Scheduler::NowMs at scheduler start). turns the whole boot log into
    // a startup profile for free.
    static void SetTimestampSource(uint64_t (*now_ms)());

    // boot log capture: every flushed line (and panic-raw output) is also
    // appended to a 4 mb linear buffer, so bare metal without a uart can
    // still dump the full log to disk (drivers/disklog.cpp).
    static const char* CaptureData();
    static uint32_t CaptureLen();
    static uint32_t CaptureCap();
    // uart cost gauge: lines flushed and tsc ticks spent in the flush (lock wait +
    // transmit), for [klsp99].
    static void FlushStats(uint64_t* lines, uint64_t* ticks);
    // uart ring: while pred() says this cpu holds the big syscall lock, a finished
    // line goes into the capture and ordered ring and leaves later; a writer outside
    // kls drains its line, idle aps call FlushDeferred. kurono.serdefer=0 keeps lines under the lock.
    static void SetDeferHook(bool (*pred)());
    static void SetDeferEnabled(bool on);
    // pred(): this cpu draws the desktop. its lines are only appended to the ring and its
    // tick sends nothing: a line in a frame cost up to 2 ms, half of a 240 hz refresh.
    // wire = true: it sends them itself again (kurono.gui.logwire=1).
    static void SetDesktopHook(bool (*pred)(), bool wire);
    // what log lines cost that cpu since the last call: tsc ticks in all, in the worst one, lines
    static void TakeDesktopCost(uint64_t* ticks, uint64_t* worst, uint32_t* lines);
    static void FlushDeferred();
    static void TestOthersStuck(bool on);   // kurono.sertest=alone: only the desktop's cpu may still send
    static void FlushAll();            // reboot / power off: the ring backlog, bounded
    static void TickDrain();           // ap timer tick: a stuck backlog, bounded
    static uint64_t UartDropped();     // uart copies dropped because the ring was full
    // enlarge the boot-log capture to 4 mb (kurono.serlog=big).
    static void     SetBigCapture(bool big);
    // session stream: StreamTotal counts every byte ever captured;
    // EnableStreamRing(power of two) keeps the newest bytes in a heap ring so
    // the disk log can cover a whole session. StreamRead copies bytes by
    // stream offset and returns 0 once the ring has been lapped past them
    // (without a ring it reads the linear capture).
    static bool     EnableStreamRing(uint32_t bytes);
    static uint64_t StreamTotal();
    static uint32_t StreamRingSize();
    static uint32_t StreamRead(uint64_t from, char* dst, uint32_t n);
    // per-line hook (cpu 0, outside the serial lock); null to clear.
    static void SetLineHook(void (*hook)());
    static void SetScreenHook(void (*hook)());
private:
    static void outb(uint16_t port, uint8_t val);
};
