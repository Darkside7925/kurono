// one kernel process samples the battery once a second. Battery::Tick caches the real source for 5 s.
// the thresholds, the saver decision, the 60 s critical countdown and the one-a-minute history sample
// all run there, never in an interrupt. the frame cap and the wallpaper pause are applied by the gui
// thread in GuiTick.
#include "power_saver.h"
#include "screen_power.h"
#include "battery.h"
#include "screen_power.h"
#include "battery_history.h"
#include "backlight.h"
#include "power.h"
#include "ui_config.h"
#include "../hal/cpufreq.h"
#include "../ui/notification.h"
#include "../ui/live_wallpaper.h"
#include "../ui/frame_pacer.h"
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"

namespace PowerSaver {
namespace {

const int LOW_PCT  = 20;
const int LOW2_PCT = 10;
const int CRIT_PCT = 5;
const uint32_t CRIT_MS = 60000u;
const uint32_t SAMPLE_MS = 60000u;

Spinlock g_lock;
// the state the getters publish is volatile and read WITHOUT the lock: the menu
// bar, the CC tile and the countdown panel poll it every frame and must never
// block the gui thread on the sampler. writers hold g_lock.
volatile bool g_manual = false;
volatile bool g_auto = true;
volatile int  g_thr = 20;
volatile uint8_t g_crit_cfg = CRIT_NONE;
volatile bool g_eff = false;
volatile bool g_user_off = false;   // user turned auto-off: do not re-enable yet

bool g_f20 = false, g_f10 = false, g_f5 = false;
volatile bool g_crit_on = false;
volatile uint32_t g_crit_end_ms = 0;
uint8_t g_crit_exec = CRIT_NONE;
bool g_suppress = false;           // after Cancel: no re-arm until +2 % or charging
uint32_t g_last_sample_ms = 0;

// really applied state, for bat.saver.caps / bat.saver.dimmed.
volatile bool g_dimmed = false;
volatile bool g_cpu_plan = false;
volatile bool g_gui_pause = false;
volatile bool g_gui_cap = false;
volatile int  g_prev_bl = -1;
volatile bool g_gui_pending = false;
volatile bool g_started = false;
volatile bool g_testing = false;

void log_str(const char* s) { SerialLogger::Log(s); }
void log_dec(int v) { SerialLogger::LogDec(v); }
bool ts_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
int ts_dec(char* d, int cap, int v) {
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0 && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n > 0 && i < cap - 1) d[i++] = t[--n];
    d[i] = 0;
    return i;
}

void apply_kernel(bool on) {
    int n = CPUFreq::CPUCount();
    bool cpu = false;
    if (on) {
        int bl = Backlight::Get();
        __atomic_store_n(&g_prev_bl, bl, __ATOMIC_RELAXED);
        if (n > 0) {
            for (int i = 0; i < n; i++) CPUFreq::SetGovernor((uint32_t)i, CPUFreq::GOV_POWERSAVE);
            cpu = true;
        }
        bool dim = false;
        if (bl >= 0) {
            int d = bl - 15;   // dim by 15 percentage points, never fully dark
            if (d < 5) d = 5;
            dim = Backlight::Set(d);
        }
        __atomic_store_n(&g_dimmed, dim, __ATOMIC_RELEASE);
        __atomic_store_n(&g_cpu_plan, cpu, __ATOMIC_RELEASE);
    } else {
        int plan = UIConfig::Int("power.plan", 1);
        CPUFreq::Governor gov = plan == 0 ? CPUFreq::GOV_PERFORMANCE
                                : plan == 2 ? CPUFreq::GOV_POWERSAVE
                                            : CPUFreq::GOV_ONDEMAND;
        if (n > 0) for (int i = 0; i < n; i++) CPUFreq::SetGovernor((uint32_t)i, gov);
        int bl = __atomic_load_n(&g_prev_bl, __ATOMIC_RELAXED);
        if (bl >= 0) Backlight::Set(bl);
        __atomic_store_n(&g_dimmed, false, __ATOMIC_RELEASE);
        __atomic_store_n(&g_cpu_plan, false, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_gui_pending, true, __ATOMIC_RELEASE);
}

// the toast body is built by hand (no snprintf in the kernel): "N% left. Plug
// in the charger." + saver note + the critical countdown note.
void post(int pct, bool saver_on, int icon, const char* title, const char* tail) {
    char body[96];
    int p = ts_dec(body, (int)sizeof(body), pct);
    auto app = [&](const char* s) { while (s && *s && p < (int)sizeof(body) - 1) body[p++] = *s++; body[p] = 0; };
    app("% left. Plug in the charger.");
    if (saver_on) app(" Battery saver is on.");
    if (tail && tail[0]) app(tail);
    NotificationManager::PostFrom("battery", title, body, icon, 6000);
}

// recompute the effective state from the current battery and apply a change.
// called by the setters; the sampler does the same inline each tick.
bool recompute(bool present, int pct, bool charging) {
    bool changed = false, on = false;
    {
        SpinLockGuard g(g_lock);
        if (charging) { g_manual = false; g_user_off = false; }
        if (g_user_off && (charging || pct > g_thr + 3)) g_user_off = false;
        bool want = present && !charging && !g_user_off &&
                    (g_manual || (g_auto && pct <= g_thr));
        changed = (want != g_eff);
        g_eff = want;
        on = want;
    }
    if (changed) apply_kernel(on);
    return on;
}

void read_battery(bool* present, int* pct, bool* charging) {
    Battery::Tick();
    *present = Battery::Present();
    *pct = *present ? Battery::Percent() : -1;
    Battery::State st = Battery::GetState();
    // unknown = plugged in but held below full (charge limit): not running down
    *charging = st != Battery::S_DISCHARGING;
}

[[noreturn]] void worker_entry() {
    SerialLogger::Log("[batt] power saver sampler online\r\n");
    for (;;) {
        if (!__atomic_load_n(&g_testing, __ATOMIC_ACQUIRE)) PowerSaver::Tick();
        ScreenPower::Tick();   // the idle timer
        Scheduler::SleepMs(1000);
    }
}

}  // namespace

void LoadSettings() {
    int a = UIConfig::Int("power.saver.auto", 1);
    int t = UIConfig::Int("power.saver.threshold", 20);
    int c = UIConfig::Int("power.critical.action", CRIT_SHUTDOWN);
    if (t < 5) t = 5;
    if (t > 50) t = 50;
    if (c < 0) c = 0;
    if (c > 2) c = 2;
    SpinLockGuard g(g_lock);
    g_auto = a != 0;
    g_thr = t;
    g_crit_cfg = (uint8_t)c;
}

void Start() {
    if (__atomic_exchange_n(&g_started, true, __ATOMIC_ACQ_REL)) return;
    Scheduler::SpawnKernelProcess("battsaver", worker_entry, PRIO_NORMAL, 64, 4096);
}

void Tick() {
    bool present, charging;
    int pct;
    read_battery(&present, &pct, &charging);
    uint32_t now = (uint32_t)Timer::GetRealMs64();

    bool fire20 = false, fire10 = false, fire5 = false;
    bool changed = false, on = false;
    bool crit_timeout = false;
    uint8_t act_exec = CRIT_NONE;
    uint8_t crit_cfg = CRIT_NONE;
    bool sample = false;
    uint32_t now_s = 0;

    {
        SpinLockGuard g(g_lock);
        if (!present) {
            changed = g_eff;
            g_eff = false;
            on = false;
            // the battery or its data went away: stop the countdown, and let it
            // start again if the level is still critical when it is back.
            if (g_crit_on) { g_crit_on = false; g_f5 = false; }
        } else {
            // re-arm hysteresis: gone back up 3 points above a threshold (or
            // charging) lets it fire again on the next drop.
            if (charging || pct > LOW_PCT + 3) g_f20 = false;
            if (charging || pct > LOW2_PCT + 3) g_f10 = false;
            if (charging || pct > CRIT_PCT + 2) g_f5 = false;
            if (g_suppress && (charging || pct >= CRIT_PCT + 2)) g_suppress = false;
            if (!charging) {
                if (pct <= LOW_PCT && !g_f20) { g_f20 = true; fire20 = true; }
                if (pct <= LOW2_PCT && !g_f10) { g_f10 = true; fire10 = true; }
                if (pct <= CRIT_PCT && !g_f5) { g_f5 = true; fire5 = true; }
            }
            if (charging) { g_manual = false; g_user_off = false; }   // off again when charging
            // a user "off" sticks until the level recovers above the threshold
            // or the machine charges, so the menu can turn auto-on off.
            if (g_user_off && (charging || pct > g_thr + 3)) g_user_off = false;
            // plugging in, or the level recovering, also stops a running countdown. the panel
            // goes away and no sleep or shutdown is queued.
            if (g_crit_on && (charging || pct >= CRIT_PCT + 2)) g_crit_on = false;
            bool want = !charging && !g_user_off && (g_manual || (g_auto && pct <= g_thr));
            changed = (want != g_eff);
            g_eff = want;
            on = want;
            crit_cfg = g_crit_cfg;

            if (fire5 && g_crit_cfg != CRIT_NONE && !g_suppress && !g_crit_on) {
                g_crit_on = true;
                g_crit_end_ms = now + CRIT_MS;
                g_crit_exec = g_crit_cfg;
            }
            if (g_crit_on && (int32_t)(now - g_crit_end_ms) >= 0) {
                g_crit_on = false;
                crit_timeout = true;
                act_exec = g_crit_exec;
            }
            if (g_last_sample_ms == 0) {
                g_last_sample_ms = now ? now : 1;
                sample = true;
            } else if (now - g_last_sample_ms >= SAMPLE_MS) {
                g_last_sample_ms = now;
                sample = true;
            }
            if (sample) now_s = (uint32_t)(TimeManager::NowUTC().us / 1000000ull);
        }
    }

    // notifications outside the lock (they take their own).
    if (fire20) post(pct, on, NotificationManager::ICON_WARNING, "Battery low", "");
    if (fire10) post(pct, on, NotificationManager::ICON_WARNING, "Battery very low", "");
    if (fire5) {
        const char* tail = crit_cfg == CRIT_SLEEP    ? " Sleeping in 60 s."
                         : crit_cfg == CRIT_SHUTDOWN ? " Shutting down in 60 s." : "";
        post(pct, on, NotificationManager::ICON_ERROR, "Battery critical", tail);
        ScreenPower::Wake("battery critical");
    }
    if (changed) apply_kernel(on);
    if (sample) {
        BatteryHistory::AddSample(pct, charging, now_s);
        BatteryHistory::Save();
    }
    if (crit_timeout) {
        PowerManager::Request(act_exec == CRIT_SLEEP ? PowerManager::ACTION_SLEEP
                                                    : PowerManager::ACTION_SHUTDOWN,
                              "battery critical");
    }
}

void GuiTick() {
    if (!__atomic_exchange_n(&g_gui_pending, false, __ATOMIC_ACQ_REL)) return;
    bool on = On();
    LiveWP::SetSaverPaused(on);
    FramePacer::SetSaverCap(on ? 60u : 0u);
    __atomic_store_n(&g_gui_pause, on, __ATOMIC_RELEASE);
    __atomic_store_n(&g_gui_cap, on, __ATOMIC_RELEASE);
}

// plain reads, no lock: polled every frame by the menu bar / CC tile / panel.
bool On()        { return g_eff; }
bool Manual()    { return g_manual; }
bool Auto()      { return g_auto; }
int  Threshold() { return g_thr; }

void SetManual(bool on) {
    {
        SpinLockGuard g(g_lock);
        g_manual = on;
        // off by hand also means "not because of auto": hold it off until the
        // level is back above the threshold or the machine charges.
        g_user_off = !on;
    }
    bool present, charging;
    int pct;
    read_battery(&present, &pct, &charging);
    recompute(present, pct, charging);
}

void SetAuto(bool on) {
    {
        SpinLockGuard g(g_lock);
        g_auto = on;
    }
    UIConfig::SetInt("power.saver.auto", on ? 1 : 0, false);
    UIConfig::Save();
    bool present, charging;
    int pct;
    read_battery(&present, &pct, &charging);
    recompute(present, pct, charging);
}

void SetThreshold(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 50) pct = 50;
    {
        SpinLockGuard g(g_lock);
        g_thr = pct;
    }
    UIConfig::SetInt("power.saver.threshold", pct, false);
    UIConfig::Save();
    bool present, charging;
    int p;
    read_battery(&present, &p, &charging);
    recompute(present, p, charging);
}

CriticalAction GetCriticalAction() { return (CriticalAction)g_crit_cfg; }

void SetCriticalAction(CriticalAction a) {
    if (a > CRIT_SHUTDOWN) a = CRIT_NONE;
    {
        SpinLockGuard g(g_lock);
        g_crit_cfg = (uint8_t)a;
        if (a == CRIT_NONE) g_crit_on = false;   // "do nothing" never leaves one running
        else if (g_crit_on) g_crit_exec = (uint8_t)a;   // the dropdown changes what zero does
    }
    UIConfig::SetInt("power.critical.action", (int)a, false);
    UIConfig::Save();
}

// the panel polls these every frame: plain reads, no lock.
bool CriticalActive() { return g_crit_on; }
int CriticalSeconds() {
    if (!g_crit_on) return 0;
    uint32_t now = (uint32_t)Timer::GetRealMs64();
    if ((int32_t)(now - g_crit_end_ms) >= 0) return 0;
    uint32_t left = g_crit_end_ms - now;
    int s = (int)((left + 999u) / 1000u);
    return s > 60 ? 60 : s;
}
void CancelCritical() {
    SpinLockGuard g(g_lock);
    g_crit_on = false;
    g_suppress = true;   // no re-arm until it rose 2 % or charged
}

bool Dimmed() { return __atomic_load_n(&g_dimmed, __ATOMIC_ACQUIRE); }

void Describe(char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!On()) return;
    int p = 0;
    auto app = [&](const char* s) {
        if (p && p < cap - 1) out[p++] = '|';
        while (s && *s && p < cap - 1) out[p++] = *s++;
        out[p] = 0;
    };
    if (__atomic_load_n(&g_cpu_plan, __ATOMIC_ACQUIRE)) app("cpu plan");
    if (__atomic_load_n(&g_gui_pause, __ATOMIC_ACQUIRE)) app("wallpaper paused");
    if (__atomic_load_n(&g_gui_cap, __ATOMIC_ACQUIRE)) app("60 fps cap");
    app("background deferred");
    if (__atomic_load_n(&g_dimmed, __ATOMIC_ACQUIRE)) app("screen dimmed");
}

// boot self-tests: kurono.batttest=1 / =seed
namespace {

int  g_fails = 0;
void fail(const char* why) {
    g_fails++;
    log_str("[batttest] FAIL "); log_str(why); log_str("\r\n");
}
int count_toast(const char* title) {
    int n = 0;
    for (int i = 0; i < NotificationManager::HistoryCount(); i++) {
        NotificationManager::Record r;
        if (NotificationManager::HistoryGet(i, &r) && ts_eq(r.app, "battery") && ts_eq(r.title, title)) n++;
    }
    return n;
}
void step(int pct, Battery::State st) {
    Battery::SetFakeReading(pct, st, 60);
    PowerSaver::Tick();
}

}  // namespace

void BootTestEntry() {
    Scheduler::SleepMs(8000);   // after the desktop, ui.conf and the service are up
    __atomic_store_n(&g_testing, true, __ATOMIC_RELEASE);   // park the sampler
    g_fails = 0;

    NotificationManager::HistoryClear();   // only this test's posts, counted by title
    PowerSaver::SetCriticalAction(CRIT_NONE);
    PowerSaver::SetAuto(true);
    PowerSaver::SetThreshold(20);
    PowerSaver::SetManual(false);
    PowerSaver::CancelCritical();
    step(30, Battery::S_DISCHARGING);   // clear SetManual(false)'s user override

    // 1: the fake source crosses 20/10/5 and each fires exactly once.
    step(21, Battery::S_DISCHARGING);
    step(19, Battery::S_DISCHARGING);
    if (count_toast("Battery low") != 1) fail("20 % did not fire once");
    step(18, Battery::S_DISCHARGING);
    step(15, Battery::S_DISCHARGING);
    if (count_toast("Battery low") != 1) fail("20 % fired twice");
    step(9, Battery::S_DISCHARGING);
    if (count_toast("Battery very low") != 1) fail("10 % did not fire once");
    step(8, Battery::S_DISCHARGING);
    step(7, Battery::S_DISCHARGING);
    if (count_toast("Battery very low") != 1) fail("10 % fired twice");
    step(4, Battery::S_DISCHARGING);
    if (count_toast("Battery critical") != 1) fail("5 % did not fire once");

    // 2: auto saver on below the threshold and off again when charging.
    step(15, Battery::S_DISCHARGING);
    if (!PowerSaver::On()) fail("auto saver did not turn on at 15 %");
    if (CPUFreq::CPUCount() > 0 && CPUFreq::GetGovernor(0) != CPUFreq::GOV_POWERSAVE)
        fail("saver did not apply the POWERSAVE plan");
    step(15, Battery::S_CHARGING);
    if (PowerSaver::On()) fail("saver stayed on while charging");
    if (CPUFreq::CPUCount() > 0) {
        int plan = UIConfig::Int("power.plan", 1);
        CPUFreq::Governor want = plan == 0 ? CPUFreq::GOV_PERFORMANCE
                                  : plan == 2 ? CPUFreq::GOV_POWERSAVE
                                              : CPUFreq::GOV_ONDEMAND;
        if (CPUFreq::GetGovernor(0) != want) fail("power plan not restored when saver turned off");
    }

    // 3: the manual switch, cleared by charging.
    step(50, Battery::S_DISCHARGING);   // on battery first: a switch set while
    PowerSaver::SetManual(true);        // charging is cleared by the state
    if (!PowerSaver::On() || !PowerSaver::Manual()) fail("manual saver did not turn on");
    step(50, Battery::S_CHARGING);
    if (PowerSaver::On() || PowerSaver::Manual()) fail("manual saver not cleared by charging");

    // 4: the history ring wraps at 1440 and survives a write+reload.
    BatteryHistory::Clear();
    for (int i = 0; i < BatteryHistory::SAMPLES + 37; i++) {
        uint32_t s = 1700000000u + (uint32_t)i * 60u;
        BatteryHistory::AddSample(30 + (i % 60), (i % 120) < 60, s);
    }
    if (BatteryHistory::Count() != BatteryHistory::SAMPLES) fail("history count != SAMPLES");
    BatteryHistory::Save();
    BatteryHistory::Clear();
    BatteryHistory::Init();
    if (BatteryHistory::Count() != BatteryHistory::SAMPLES) fail("history did not persist");
    int bc = BatteryHistory::BucketCount();
    if (bc <= 0 || bc > BatteryHistory::BUCKETS) fail("bucket count out of range");
    int avg = -1; bool any = false;
    if (!BatteryHistory::Bucket(bc > 0 ? bc - 1 : 0, &avg, &any)) fail("newest bucket unreadable");

    // 5: the critical countdown is armed and Cancel disarms it, no re-arm.
    PowerSaver::SetCriticalAction(CRIT_SLEEP);
    step(50, Battery::S_CHARGING);            // reset the fired flags
    step(4, Battery::S_DISCHARGING);
    if (!PowerSaver::CriticalActive()) fail("critical countdown not armed at 5 %");
    int secs = PowerSaver::CriticalSeconds();
    if (secs <= 0 || secs > 60) fail("critical countdown seconds out of range");
    PowerSaver::CancelCritical();
    if (PowerSaver::CriticalActive()) fail("Cancel did not clear the countdown");
    if (PowerManager::Busy()) fail("Cancel left a power action queued");
    step(4, Battery::S_DISCHARGING);
    if (PowerSaver::CriticalActive()) fail("countdown re-armed after Cancel");

    // charging, or a recovered level, stops a running countdown. doing nothing
    // while one runs clears it too.
    PowerSaver::SetCriticalAction(CRIT_SHUTDOWN);
    step(50, Battery::S_CHARGING);
    step(4, Battery::S_DISCHARGING);
    if (!PowerSaver::CriticalActive()) fail("countdown not armed for the charge test");
    step(4, Battery::S_CHARGING);
    if (PowerSaver::CriticalActive()) fail("countdown survived charging");
    if (PowerManager::Busy()) fail("charging left a power action queued");
    PowerSaver::SetCriticalAction(CRIT_SLEEP);
    step(50, Battery::S_CHARGING);
    step(4, Battery::S_DISCHARGING);
    if (!PowerSaver::CriticalActive()) fail("countdown not armed for the none test");
    PowerSaver::SetCriticalAction(CRIT_NONE);
    if (PowerSaver::CriticalActive()) fail("CRIT_NONE left the countdown running");
    PowerSaver::SetCriticalAction(CRIT_NONE);

    if (g_fails) {
        SerialLogger::Log("[batttest] FAIL "); log_dec(g_fails); SerialLogger::Log(" check(s)\r\n");
    } else {
        SerialLogger::Log("[batttest] PASS\r\n");
    }
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.batttest=notify: after the desktop is up, cross 20 % so a fresh warning
// toast is on screen for the low-battery screenshot. Screenshot aid only.
void BootNotifyEntry() {
    Scheduler::SleepMs(12000);
    Battery::SetFakeReading(50, Battery::S_CHARGING, 60);   // reset the fired flags
    PowerSaver::Tick();
    Battery::SetFake(19, 0, false);                        // discharging at 19 %
    PowerSaver::Tick();
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.battcrit=N: the critical action for this boot only (screenshot/test of
// the countdown). never saved, so the next boot is the user's setting.
void SetCriticalActionBoot(CriticalAction a) {
    if (a > CRIT_SHUTDOWN) a = CRIT_NONE;
    SpinLockGuard g(g_lock);
    g_crit_cfg = (uint8_t)a;
}

void BootSeedEntry() {
    Scheduler::SleepMs(500);
    __atomic_store_n(&g_testing, true, __ATOMIC_RELEASE);
    BatteryHistory::Seed24h();
    int pct = 37;
    int n = BatteryHistory::Count();
    BatteryHistory::Sample s;
    if (n > 0 && BatteryHistory::Get(n - 1, &s)) pct = s.pct;
    Battery::SetFake(pct, 0, false);   // present and discharging, no drain
    __atomic_store_n(&g_testing, false, __ATOMIC_RELEASE);
    SerialLogger::Log("[batttest] seeded 24 h history, battery ");
    SerialLogger::LogDec(pct);
    SerialLogger::Log("% discharging\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace PowerSaver

// end
