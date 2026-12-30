// three seconds after the desktop every step from the driver's job to the pointer
// is checked; a missing one restarts the driver, up to five times, until the
// first touch moves it. one [tp-start] line per boot and TPSTART.LOG record each step.

#include "kld_touch.h"
#include "kld_auto.h"
#include "kld_broker.h"
#include "kld_supervisor.h"
#include "kcrash.h"
#include "../drivers/disklog.h"
#include "../drivers/rtc.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"

// the interrupt lines of one family's containers: how many, deliveries, how many are paused
namespace KldBroker { void LineReport(const char* family, uint32_t* lines, uint32_t* fired, uint32_t* paused); }

namespace KldTouch {
namespace {

constexpr int  MAX_TRIES = 5;
constexpr int  FILE_MAX = 12 * 1024;      // about forty starts
const char FILE83[] = "TPSTART LOG";

// what the driver container says about itself, once a second (KLD_OP_TP_STATE)
struct State { uint32_t pid, flags, came, rescues, low_same; uint64_t ms; };
State g_state;
volatile bool g_desktop;
int  g_tries;
char g_why[MAX_TRIES][24];
char g_file[FILE_MAX + 1024];
int  g_file_n = -1;                       // bytes of the older starts, -1: not read yet

struct Line {
    char b[900]; int n = 0;
    void s(const char* t) { while (*t && n < (int)sizeof(b) - 3) b[n++] = *t++; }
    void d(uint64_t v) { char t[21]; int i = 20; t[20] = 0; do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v); s(t + i); }
    void d2(uint32_t v) { if (v < 10) s("0"); d(v); }
    void h(uint64_t v) { char t[17]; for (int i = 0; i < 16; i++) t[i] = "0123456789ABCDEF"[(v >> (60 - 4 * i)) & 15]; t[16] = 0; s(t); }
};

void keep(Line& l)
{
    if (!DiskLog::Ready()) return;
    if (g_file_n < 0) {
        const int64_t got = DiskLog::ReadRootFileAt(FILE83, 0, g_file, FILE_MAX);
        g_file_n = got > 0 ? (int)got : 0;
        while (g_file_n && !g_file[g_file_n - 1]) g_file_n--;
        // room for this start: the oldest lines go
        int cut = g_file_n > FILE_MAX - 1024 ? g_file_n - (FILE_MAX - 1024) : 0;
        while (cut && cut < g_file_n && g_file[cut - 1] != '\n') cut++;
        for (int i = cut; i < g_file_n; i++) g_file[i - cut] = g_file[i];
        g_file_n -= cut;
    }
    int n = g_file_n;
    for (int i = 0; i < l.n; i++) g_file[n++] = l.b[i];
    if (DiskLog::WriteRootFileReplace(FILE83, g_file, (uint32_t)n) != 0)
        SerialLogger::Log("[tp-start] TPSTART.LOG could not be written\r\n");
}

void say(const char* verdict, uint64_t up_ms)
{
    uint32_t fired = 0, masked = 0, lines = 0, frames = 0, moves = 0;
    KldBroker::LineReport("i2chid", &lines, &fired, &masked);
    Counts(&frames, &moves);
    const State st = g_state;
    const int job = KldAuto::PadJob();
    Line l;
    l.s("[tp-start] ");
    RTC::Date dt; RTC::Time tm;
    if (RTC::ReadDateTime(dt, tm)) {
        l.d(dt.year); l.s("-"); l.d2(dt.mon); l.s("-"); l.d2(dt.dom); l.s(" ");
        l.d2(tm.h); l.s(":"); l.d2(tm.m); l.s(":"); l.d2(tm.s); l.s(" ");
    }
    l.s(verdict);
    l.s(" up_ms="); l.d(up_ms);
    l.s(" cpus="); l.d(SMP::OnlineCount());
    l.s(" job="); l.s(job == 0 ? "none" : job == 1 ? "lost" : "taken");
    l.s(" driver="); l.s(KldSupervisor::Running("i2chid") ? "runs" : KldSupervisor::Parked("i2chid") ? "stopped" : "not-running");
    if (!st.ms) l.s(" state=none");
    else {
        l.s(" pad="); l.s(st.flags & TPS_NAMED ? "in-tables" : "not-in-tables");
        l.s(" i2c="); l.s(st.flags & TPS_CLIENT ? "yes" : "no");
        l.s(" bound="); l.s(st.flags & TPS_BOUND ? "yes" : "no");
        l.s(" level="); l.s(!(st.flags & TPS_LEVEL) ? "?" : st.flags & TPS_LOW ? "low" : "high");
        l.s(" pad_irqs="); l.d(st.came);
        l.s(" rescues="); l.d(st.rescues);
        if (st.flags & TPS_POLLING) l.s(" by-hand");
    }
    l.s(" lines="); l.d(lines); l.s(" line_irqs="); l.d(fired); l.s(" paused="); l.d(masked);
    l.s(" reports="); l.d(frames); l.s(" moves="); l.d(moves);
    l.s(" new_starts="); l.d((uint64_t)g_tries);
    for (int i = 0; i < g_tries; i++) { l.s(i ? "," : " because="); l.s(g_why[i]); }
    l.s(" build="); l.h(KPanicLog::BuildId());
    l.s("\r\n");
    l.b[l.n] = 0;
    SerialLogger::Log(l.b);
    keep(l);
}

// what is wrong right now: null = nothing, "" = too early to say
const char* wrong(uint64_t now, uint64_t since, uint32_t* pid_run, bool busy)
{
    const int job = KldAuto::PadJob();
    if (job == 0) return "no-job";
    if (job == 1) return "job-lost";
    if (!KldSupervisor::Running("i2chid"))
        return KldSupervisor::Parked("i2chid") ? "driver-stopped" : now - since > 20000 ? "driver-not-running" : "";
    const State st = g_state;
    // on the laptop the driver speaks after a third of a second. one that already sends touches is only
    // slow, on a loaded test machine: it was stopped in the middle of its start.
    if (!st.ms || st.pid == *pid_run) return now - since > 15000 && !busy ? "driver-silent" : "";
    if (!(st.flags & TPS_NAMED)) return nullptr;      // no touchpad in this pc's tables: nothing to start
    if (!(st.flags & TPS_CLIENT)) return now - since > 6000 ? "no-i2c-device" : "";
    if (!(st.flags & TPS_BOUND)) return now - since >= 3000 ? "driver-not-bound" : "";
    if (st.flags & TPS_POLLING) return "no-interrupts";
    if (st.low_same >= 3) return "touch-without-interrupt";
    return nullptr;
}

void check_entry()
{
    while (!__atomic_load_n(&g_desktop, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(200);
    const uint64_t desk = Scheduler::NowMs();
    Scheduler::SleepMs(3000);
    uint64_t since = desk;
    uint32_t old_pid = 0;                 // the instance that was given up: its last words do not count
    bool said_ok = false, gave_up = false;
    uint32_t last_frames = 0; uint64_t frames_ms = 0;
    uint32_t seen = 0, rising = 0;        // a touch counts when the pointer moves in two checks in a row
    for (;; Scheduler::SleepMs(1000)) {
        const uint64_t now = Scheduler::NowMs();
        if (!KldAuto::PadWanted()) { since = now; continue; }
        uint32_t frames = 0, moves = 0;
        Counts(&frames, &moves);
        if (frames != last_frames) { last_frames = frames; frames_ms = now; }
        const char* w = wrong(now, since, &old_pid, frames && now - frames_ms < 5000);
        rising = seen && moves > seen ? rising + 1 : 0;
        seen = moves ? moves : 1;
        if (rising >= 2 && !w) { say("TOUCHED", now - desk); break; }
        if (!w) {
            const bool none = !(g_state.flags & TPS_NAMED);
            if (!said_ok) { say(none ? "NO-TOUCHPAD" : "READY", now - desk); said_ok = true; }
            if (none) break;
            continue;
        }
        if (!w[0] || gave_up) continue;
        if (g_tries >= MAX_TRIES) { say("FAILED", now - desk); gave_up = true; continue; }
        int i = 0;
        for (; w[i] && i < 23; i++) g_why[g_tries][i] = w[i];
        g_why[g_tries][i] = 0;
        say("START-ANEW", now - desk);
        const uint32_t pid = g_state.pid;
        g_tries++;
        if (KldAuto::PadStartAnew()) { old_pid = pid; said_ok = false; }
        since = Scheduler::NowMs();
    }
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace

void DesktopUp() { __atomic_store_n(&g_desktop, true, __ATOMIC_RELEASE); }
int  NewStarts() { return g_tries; }

void ContainerState(uint32_t pid, uint32_t flags, uint32_t came, uint32_t rescues)
{
    State& s = g_state;
    const bool same = s.pid == pid && s.came == came && (flags & TPS_LOW) && (s.flags & TPS_LOW);
    s.low_same = same ? s.low_same + 1 : 0;
    s.pid = pid; s.flags = flags; s.came = came; s.rescues = rescues;
    s.ms = Scheduler::NowMs() + 1;
}

void StartCheck()
{
    Scheduler::SpawnKernelProcess("tp-start", check_entry, PRIO_LOW, 64, 32 * 1024);
}

}  // namespace KldTouch
// end of file.
