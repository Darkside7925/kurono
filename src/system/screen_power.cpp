// screen_power: see screen_power.h.
#include "../proc/kernel_processes.h"
#include "../system/kswap.h"
#include "screen_power.h"
#include "hw_trial.h"
#include "alarm_service.h"
#include "backlight.h"
#include "battery.h"
#include "error_screen.h"
#include "freeze.h"
#include "input_manager.h"
#include "power.h"
#include "setup_screen.h"
#include "ui_config.h"
#include "user_mgmt.h"
#include "../drivers/ahci.h"
#include "../drivers/audio_mixer.h"
#include "../drivers/graphics.h"
#include "../drivers/intel_accel.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/nvme.h"
#include "../drivers/outputs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../kernel/kld_acpi_events.h"
#include "../proc/scheduler.h"
#include "../net/tcpip.h"
#include "../security/ksa.h"
#include "../ui/boot_anim.h"
#include "../ui/gui_lock.h"
#include "../ui/live_wallpaper.h"
#include "../ui/lockscreen.h"

namespace ScreenPower {
namespace {

bool g_idle_ok = true;
bool g_pause_apps = false;
bool g_auto_in = false;
volatile bool g_off = false;
volatile bool g_wake = false;
volatile bool g_want_off = false;
volatile bool g_want_sleep = false;
volatile bool g_want_lock = false;
volatile bool g_gate_busy = false;   // going off, or locking after it
volatile bool g_lid_closed = false;
volatile bool g_locked_here = false;   // locked by us, not the sign-in after a boot
volatile uint64_t g_input_ms = 0;
volatile uint64_t g_test_idle_ms = 0;  // kurono.powertest only
char g_why[24] = { 0 };
char g_wake_why[24] = { 0 };
char g_test[200] = { 0 };

void copy(char* d, int cap, const char* s) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } d[i] = 0; }
bool eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool take(volatile bool* f) { return __atomic_exchange_n(f, false, __ATOMIC_ACQ_REL); }
void say(const char* s, const char* why) {
    SerialLogger::Log("[screen] "); SerialLogger::Log(s); SerialLogger::Log(why); SerialLogger::Log("\r\n");
}

// the pointer has no single place every driver goes through, so where it is and
// whether its button is down are compared with the last look.
struct PointerWatch {
    int x = -1, y = -1;
    bool down = false;
    void rest() { x = Mouse::mx; y = Mouse::my; down = Mouse::IsLeftDown(); }
    bool moved(int slack) {
        int dx = Mouse::mx - x, dy = Mouse::my - y;
        bool now_down = Mouse::IsLeftDown();
        bool m = dx > slack || dx < -slack || dy > slack || dy < -slack || (now_down && !down);
        down = now_down;
        return m;
    }
};
PointerWatch g_tick_pw;   // the idle timer's look

uint32_t limit_ms() {
    bool batt = Battery::Present() && Battery::GetState() == Battery::S_DISCHARGING;
    int m = batt ? UIConfig::Int("power.off_battery", 5) : UIConfig::Int("power.off_ac", 15);
    uint32_t ms = m <= 0 ? 0 : (uint32_t)(m > 240 ? 240 : m) * 60000u;
    // a locked screen nobody signs in to has no reason to stay lit
    if (ms > 60000u && g_locked_here && LockScreen::IsUp()) ms = 60000u;
    return ms;
}

bool can_go_off() {
    return !SetupScreen::IsOpen() && !BootAnim::CoversScreen() && !KSA::SecureDesktopActive() &&
           !ErrorScreen::Active() && !PowerManager::Ending();
}

void paint_black() {
    GuiLockGuard g;
    IntelAccel::CursorHideAll();
    Graphics::ClearClipRect();
    Graphics::ClearScissor();
    Graphics::ClearDirtyRegions();
    Graphics::FillRect(0, 0, Graphics::GetWidth(), Graphics::GetHeight(), 0xFF000000u);
    Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
    Graphics::SwapBuffers();
    Graphics::PresentVirtioIfActive();
}

void drop_input() {
    InputManager::DiscardPendingKeys();
    Keyboard::FlushBuffers();
    while (Mouse::HasEvent()) Mouse::GetEvent();
    Mouse::DropClicks();
    (void)Mouse::RightClicked();
}

// black until something wakes it. runs on the gui thread, no lock held.
void stay_off() {
    bool pause = take(&g_want_sleep) && g_pause_apps;
    g_wake = false;
    g_wake_why[0] = 0;
    g_off = true;
    say("off: ", g_why);
    LiveWP::SetLocked(true);
    paint_black();
    // the lamp only where kurono.backlight=1 allowed register writes; an oled
    // panel shows black with its pixels off anyway.
    bool lamp = Backlight::Blank(true);
    if (pause) { ProcessFreeze::FreezeAll(); say("programs paused", ""); }
    PointerWatch pw;
    pw.rest();
    uint64_t t0 = Timer::GetRealMs64();
    while (!g_wake) {
        Scheduler::SleepMs(pause ? 100u : 30u);
        if (PowerManager::Ending()) { copy(g_wake_why, sizeof(g_wake_why), "power action"); break; }
        if (KSA::SecureDesktopActive()) { copy(g_wake_why, sizeof(g_wake_why), "approval prompt"); break; }
        // the hand that clicked Sleep is still on the mouse, and a closed lid
        // presses on the touchpad: neither is somebody asking
        if (g_lid_closed || Timer::GetRealMs64() - t0 < 1500u) pw.rest();
        else if (pw.moved(3)) { copy(g_wake_why, sizeof(g_wake_why), "pointer"); break; }
        { GuiLockGuard g; AlarmService::Tick(); }   // alarms ring in the dark too
        KSwap::GuiPump();        // a kernel swap in the night
        KernelProcesses::GuiIsHere();   // dark is not frozen: a record was written ten seconds into every dark screen
        if (!g_lid_closed && AlarmService::Ringing()) { copy(g_wake_why, sizeof(g_wake_why), "alarm"); break; }
    }
    if (pause) ProcessFreeze::ThawAll();
    if (lamp) Backlight::Blank(false);
    LiveWP::SetLocked(false);
    drop_input();
    g_input_ms = Timer::GetRealMs64();
    g_off = false;
    say("on: ", g_wake_why[0] ? g_wake_why : "key");
}

void repaint() {
    Keyboard::FlushBuffers();
    Mouse::SetAutoDraw(false);
    Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
    Graphics::MarkUIDirty();
}

void lock_now() {
    // with no account the lock screen is the first-account wizard
    if (UserManager::GetUserCount() == 0) { say("no account, not locked", ""); repaint(); return; }
    g_locked_here = true;
    g_input_ms = Timer::GetRealMs64();
    LockScreen::Show();
    g_locked_here = false;
    repaint();
}

// the pending off request, when nothing on screen forbids it
bool take_off() {
    if (!g_want_off || !can_go_off()) return false;
    g_want_off = false;
    return true;
}

}  // namespace

void SetIdleAllowed(bool on) { g_idle_ok = on; }
void SetPauseApps(bool on) { g_pause_apps = on; }
void SetAutoSignedIn(bool on) { g_auto_in = on; }
bool IsOff() { return g_off; }
bool LockPending() { return g_want_lock && UserManager::GetUserCount() > 0; }
bool PromptBlocked() {
    return g_off || g_gate_busy || LockPending() || LockScreen::IsUp();
}
bool LocksWhenOff() { return !g_auto_in && UIConfig::Bool("power.off_lock", true); }
uint32_t IdleMs() {
    if (g_off) return 0xFFFFFFFFu;
    const uint64_t at = __atomic_load_n(&g_input_ms, __ATOMIC_RELAXED), now = Timer::GetRealMs64();
    return now - at > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(now - at);
}

void NoteInput() {
    __atomic_store_n(&g_input_ms, Timer::GetRealMs64(), __ATOMIC_RELAXED);
    if (g_off) __atomic_store_n(&g_wake, true, __ATOMIC_RELEASE);
}

void Wake(const char* why) {
    if (!g_off) return;
    copy(g_wake_why, sizeof(g_wake_why), why);
    __atomic_store_n(&g_wake, true, __ATOMIC_RELEASE);
}

void RequestOff(const char* why, bool sleep) {
    if (g_off) return;
    copy(g_why, sizeof(g_why), why);
    g_want_sleep = sleep;
    __atomic_store_n(&g_want_off, true, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();   // an idle gui loop sleeps
}

void RequestLock() {
    __atomic_store_n(&g_want_lock, true, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
}

void LidChanged(bool open) {
    g_lid_closed = !open;
    if (open) { Wake("lid"); return; }
    // closing the lid is how a docked laptop is used
    if (Outputs::Connected() > 1) { say("lid closed, another screen is on", ""); return; }
    int a = UIConfig::Int("power.lid", LID_OFF);
    if (a == LID_OFF) RequestOff("lid", false);
    else if (a == LID_SLEEP) PowerManager::Request(PowerManager::ACTION_SLEEP, "lid");
    else if (a == LID_SHUTDOWN) PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "lid");
}

void PowerButton() {
    if (g_off) { Wake("power button"); return; }
    // the screen may be black because of the driver on trial: the button must end this,
    // whatever Settings says
    if (HwTrial::Watching()) { PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "acpi power button"); return; }
    int a = UIConfig::Int("power.button", BTN_SHUTDOWN);
    if (a == BTN_OFF) { RequestOff("power button", false); return; }
    if (a == BTN_NOTHING) { say("power button ignored (Settings)", ""); return; }
    PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "acpi power button");
}

void Tick() {
    uint64_t now = Timer::GetRealMs64();
    if (!g_input_ms) g_input_ms = now;
    if (g_off || g_want_off) return;
    if (g_tick_pw.moved(0)) { g_tick_pw.rest(); g_input_ms = now; }
    uint32_t lim = g_idle_ok ? limit_ms() : 0;
    if (!lim || now - g_input_ms + g_test_idle_ms < lim) return;
    g_test_idle_ms = 0;
    // sound is somebody watching or listening
    if (!can_go_off() || AudioMixer::Audible()) { g_input_ms = now; return; }
    RequestOff("no input", false);
}

bool GuiGate() {
    if (take(&g_want_lock)) { lock_now(); return true; }
    if (!take_off()) return false;
    // decided before the picture goes
    bool lock = !g_auto_in && UIConfig::Bool("power.off_lock", true);
    g_gate_busy = true;
    stay_off();
    if (lock) lock_now(); else repaint();
    g_gate_busy = false;
    return true;
}

bool LockGate() {
    take(&g_want_lock);   // already locked
    // the desktop's frame loop is not running, and it is what rings alarms
    static uint32_t s_alarm = 0;
    uint32_t now = Timer::GetRealMs();
    if (now - s_alarm >= 200u) { s_alarm = now; GuiLockGuard g; AlarmService::Tick(); }
    if (!take_off()) return false;
    stay_off();
    LiveWP::SetLocked(true);
    return true;
}

// kurono.powertest takes step+step+... and drives the same entry points hardware
// does, one log line each. steps: wait:N, key, lid:0|1, button, sleep, lock, off,
// batt:PCT[c|u], net, disk:N, conf:key=value, idle:N, want:on|off|locked.
void SetTest(const char* steps) { copy(g_test, sizeof(g_test), steps); }

void BootTestEntry() {
    Scheduler::SleepMs(12000);
    int fails = 0;
    g_auto_in = false;   // the test boots sign in by themselves, and lock too
    const char* p = g_test;
    while (*p) {
        char st[64]; int n = 0;
        while (*p && *p != '+') { if (n < 63) st[n++] = *p; p++; }
        st[n] = 0;
        if (*p == '+') p++;
        char* a = st;
        while (*a && *a != ':') a++;
        if (*a) *a++ = 0;
        int v = 0;
        for (const char* q = a; *q >= '0' && *q <= '9'; q++) v = v * 10 + (*q - '0');
        SerialLogger::Log("[powertest] "); SerialLogger::Log(st); SerialLogger::Log(" "); SerialLogger::Log(a); SerialLogger::Log("\r\n");
        if (eq(st, "wait")) Scheduler::SleepMs((uint32_t)v * 1000u);
        else if (eq(st, "key")) { InputManager::QueueTestKey(KEY_LSHIFT, true); InputManager::QueueTestKey(KEY_LSHIFT, false); }
        else if (eq(st, "lid")) {   // the container's own entry
            KldAcpiEvents::SetEnabled(true);
            KldAcpiEvents::Report(KldAcpiEvents::EV_LID, v ? 1 : 0);
        }
        else if (eq(st, "button")) PowerManager::NotifyPowerButton();
        else if (eq(st, "sleep")) PowerManager::Request(PowerManager::ACTION_SLEEP, "powertest");
        else if (eq(st, "lock")) RequestLock();
        else if (eq(st, "net")) {   // the gateway of qemu's own network answers
            int rtt = 0;
            bool ok = false;
            for (int k = 0; k < 10 && !ok; k++) ok = TCPStack::Ping(0x0A000202u, 1000, &rtt);
            SerialLogger::Log(ok ? "[powertest] ok net\r\n" : "[powertest] FAIL net\r\n");
            if (!ok) fails++;
        }
        else if (eq(st, "disk")) {   // writes a file, saves everything and reads the disk again
            static uint8_t sec[512];
            char txt[16] = "s3disk-0"; txt[7] = (char)('0' + v % 10);
            KVFS::WriteString("/home/user/s3_disk_test", txt);
            bool ok = (!NVMe::IsDetected() || NVMe::Read(1, 1, sec)) && PersistStore::SaveTree();
            for (int k = 0; k < Ahci::GetPortCount(); k++) if (!Ahci::Read(Ahci::GetPort(k)->port, 1, 1, sec)) ok = false;
            SerialLogger::Log(ok ? "[powertest] ok disk\r\n" : "[powertest] FAIL disk\r\n");
            if (!ok) fails++;
        }
        else if (eq(st, "off")) RequestOff("powertest", false);
        else if (eq(st, "idle")) {
            g_test_idle_ms = (uint64_t)v * 1000u;   // may be longer than the machine is up
        }
        else if (eq(st, "batt")) {
            const char* e = a; while (*e >= '0' && *e <= '9') e++;
            Battery::SetFakeReading(v, *e == 'c' ? Battery::S_CHARGING : *e == 'u' ? Battery::S_UNKNOWN : Battery::S_DISCHARGING, -1);
        }
        else if (eq(st, "conf") || eq(st, "confsave")) {   // confsave writes ui.conf too
            char* e = a; while (*e && *e != '=') e++;
            if (*e) *e++ = 0;
            UIConfig::Set(a, e, eq(st, "confsave"));
        }
        else if (eq(st, "want")) {
            Scheduler::SleepMs(2000);
            bool ok = eq(a, "off") ? g_off : eq(a, "locked") ? (!g_off && LockScreen::IsUp()) : (!g_off && !LockScreen::IsUp());
            SerialLogger::Log(ok ? "[powertest] ok " : "[powertest] FAIL "); SerialLogger::Log(a); SerialLogger::Log("\r\n");
            if (!ok) fails++;
        }
        else { SerialLogger::Log("[powertest] FAIL unknown step\r\n"); fails++; }
    }
    SerialLogger::Log(fails ? "[powertest] DONE with failures\r\n" : "[powertest] DONE all ok\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace ScreenPower

// end of file.
