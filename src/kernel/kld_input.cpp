// KldInput: the kernel half of the touchpad pointer bridge.
//
// the container has already applied the touchpad semantics (one finger move,
// tap click, two-finger scroll, palm ignore). this file only turns the result
// into a boot-protocol mouse report and calls the public USB-HID injection
// path, so the desktop sees exactly the same Mouse::Event/RingPush stream as a
// real PS/2 or USB mouse.

#include "kld_input.h"
#include "../system/ui_config.h"   // tap to click
#include "../system/hw_trial.h"   // shared start guard
#include "kld_auto.h"   // kurono.kld.hid=tablet selects the pointer half
#include "../drivers/mouse.h"
#include "../drivers/keyboard.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "tap_guard.h"

extern volatile uint64_t g_kbd_typed_ms;   // drivers/keyboard.cpp

// InputManager's key-down queue counter (system/input_manager.cpp): the
// usbhid boot test reads it to prove a bridged key edge reached InputManager.
extern volatile uint32_t g_imdbg[4];

namespace KldInput {

static bool g_verbose;
static uint32_t g_events, g_sum_dx, g_sum_dy;
static uint32_t g_key_reports;
static uint32_t g_last_key_usage;
static uint32_t g_abs_reports;
static uint32_t g_abs_moved;   // samples whose decode actually moved the cursor

void SetVerbose(bool on) { g_verbose = on; }

uint32_t KeyReports() { return __atomic_load_n(&g_key_reports, __ATOMIC_ACQUIRE); }
uint32_t LastKeyUsage() { return __atomic_load_n(&g_last_key_usage, __ATOMIC_ACQUIRE); }
uint32_t AbsReports() { return __atomic_load_n(&g_abs_reports, __ATOMIC_ACQUIRE); }
uint32_t AbsMoved()   { return __atomic_load_n(&g_abs_moved, __ATOMIC_ACQUIRE); }

// a boot-protocol keyboard report from the container's usbhid. the kernel's
// native USB path is Keyboard::ProcessUSBReport(device_id, report, length),
// which decodes report[0] (modifier bitmap) and report[2..7] (key usages) and
// calls the InputManager callback for every edge. a usb keyboard claims a
// device slot via AddUSBDevice so the same report is diffed against the right
// previous state; one slot (id 0) is enough, and two containers cannot run a
// keyboard at once. untrusted producer: rate-limit the log, never per event.
//
void Key(const uint8_t report[8])
{
    static bool slot_added;
    if (!slot_added) {
        slot_added = true;
        Keyboard::AddUSBDevice(0);
        SerialLogger::Log("[kld-input] keyboard bridge active\r\n");
    }
    __atomic_add_fetch(&g_key_reports, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_last_key_usage, report[2], __ATOMIC_RELEASE);
    Keyboard::ProcessUSBReport(0, report, 8);
}

// kurono.tp.fine=0: whole notches from the pad.
static int g_fine = 1;
void SetFineScroll(bool on) { g_fine = on ? 1 : 0; }

static int clamp8(int v)
{
    if (v < -127) return -127;
    if (v > 127) return 127;
    return v;
}

// the touchpad bridge is an untrusted producer of a pointer stream, so it is rate limited, and then
// the kernel decodes what it sends. At most one sample per ms gets through, with no serial line per
// event. Excess samples are counted and reported once per second. The synthetic boot test takes a
// handful of samples and never reaches the budget.
static void hw_touchpad_ok()
{
    static bool done;
    if (done) return;
    done = true;
    HwTrial::St st;
    if (HwTrial::GetState("touchpad", &st) && st.marked) HwTrial::Healthy("touchpad");
}

void PointerAbs(int x, int y, uint32_t buttons)
{
    uint64_t now = Scheduler::NowMs() / 1000;
    static uint64_t win_ms;
    static uint32_t win_n, win_drop;
    if (now != win_ms) {
        if (win_ms && (win_n || win_drop)) {
            SerialLogger::Log("[kld-input] abs summary events=");
            SerialLogger::LogDec((int)win_n);
            SerialLogger::Log(" dropped=");
            SerialLogger::LogDec((int)win_drop);
            SerialLogger::Log("\r\n");
        }
        win_ms = now;
        win_n = 0;
        win_drop = 0;
    }
    if (++win_n > 1000) {
        win_drop++;
        return;
    }
    if (x < 0) x = 0; else if (x > 0x7FFF) x = 0x7FFF;
    if (y < 0) y = 0; else if (y > 0x7FFF) y = 0x7FFF;
    // bit 0x100: a tap made this press or release (tp_bridge.c)
    if (buttons & 0x100) {
        if (!UIConfig::Int("input.tap_click", 1)) return;
        buttons &= ~0x100u;
    }
    static bool announced;
    if (!announced) {
        announced = true;
        SerialLogger::Log("[kld-input] tablet bridge active\r\n");
    }
    __atomic_add_fetch(&g_abs_reports, 1, __ATOMIC_ACQ_REL);
    uint8_t rep[6];
    rep[0] = (uint8_t)(buttons & 0x1f);
    rep[1] = (uint8_t)(x & 0xFF);
    rep[2] = (uint8_t)((x >> 8) & 0xFF);
    rep[3] = (uint8_t)(y & 0xFF);
    rep[4] = (uint8_t)((y >> 8) & 0xFF);
    rep[5] = 0;   // wheel: a tablet has none
    hw_touchpad_ok();
    int was_x = Mouse::mx, was_y = Mouse::my;
    Mouse::ProcessUSBAbsReport(rep, 6);
    // the decoder updates the desktop cursor synchronously (EmitHostAbsoluteSample
    // -> mx/my); a sample that moved it proves the whole absolute-pointer route,
    // not just that the broker call succeeded.
    if (Mouse::mx != was_x || Mouse::my != was_y)
        __atomic_add_fetch(&g_abs_moved, 1, __ATOMIC_ACQ_REL);
}

// press and release of one tap share the verdict. input.tap_guard=0 lets every tap through.
static uint64_t g_pad_moved_ms;
static bool tap_refused(uint32_t buttons)
{
    static bool refused;
    if (!(buttons & 0x1f)) { bool r = refused; refused = false; return r; }
    const uint64_t now = Scheduler::NowMs(), typed = g_kbd_typed_ms;
    const TapGuard::Why why = UIConfig::Int("input.tap_guard", 1) ? TapGuard::Judge(now, typed, g_pad_moved_ms) : TapGuard::OK;
    refused = why != TapGuard::OK;
    static uint64_t said_ms;
    if (now - said_ms >= 200) {   // an untrusted producer: a few lines a second at most
        said_ms = now;
        SerialLogger::Log(why == TapGuard::TYPING ? "[tap] ignored, typing" : why == TapGuard::MOVING ? "[tap] ignored, moving" : "[tap] click");
        SerialLogger::Log(" key_ms="); SerialLogger::LogDec(typed && now - typed < 60000 ? (int)(now - typed) : -1);
        SerialLogger::Log(" move_ms="); SerialLogger::LogDec(g_pad_moved_ms && now - g_pad_moved_ms < 60000 ? (int)(now - g_pad_moved_ms) : -1);
        SerialLogger::Log("\r\n");
    }
    return refused;
}

void Pointer(int dx, int dy, uint32_t buttons, int wheel)
{
    // untrusted producer: at most 1000 events/s (one per ms), no per-event
    // serial line. excess is dropped and counted once per second.
    uint64_t now = Scheduler::NowMs() / 1000;   // the window is one SECOND
    static uint64_t win_ms;
    static uint32_t win_n, win_drop;
    if (now != win_ms) {
        if (win_ms && (win_n || win_drop)) {
            SerialLogger::Log("[kld-input] summary events=");
            SerialLogger::LogDec((int)win_n);
            SerialLogger::Log(" dropped=");
            SerialLogger::LogDec((int)win_drop);
            SerialLogger::Log("\r\n");
        }
        win_ms = now;
        win_n = 0;
        win_drop = 0;
    }
    if (++win_n > 1000) {
        win_drop++;
        return;
    }
    // bits 0x200 / 0x400: two fingers scroll by 1/120 of a notch / they lifted (lx_tp_bridge.c)
    if (buttons & 0x600) {
        if (wheel > 12000) wheel = 12000; else if (wheel < -12000) wheel = -12000;
        g_events++;
        hw_touchpad_ok();
        if (g_fine) { Mouse::FingerScroll(wheel, (buttons & 0x400) != 0); return; }
        static int s_part;
        if (buttons & 0x400) s_part = 0;
        s_part += wheel;
        for (int n = 0; n < 100 && (s_part >= 120 || s_part <= -120); n++) {
            const int d = s_part > 0 ? 1 : -1;
            s_part -= d * 120;
            uint8_t rp[4] = { (uint8_t)(buttons & 0x1f), 0, 0, (uint8_t)(int8_t)d };
            Mouse::ProcessInjectedReport(rp, 4);
        }
        return;
    }
    // bit 0x100: a tap made this press or release; the relative bridge must
    // honour the same live Switch as the absolute one.
    if (buttons & 0x100) {
        if (!UIConfig::Int("input.tap_click", 1)) return;
        if (tap_refused(buttons)) return;
        buttons &= ~0x100u;
    } else if (dx || dy) {
        g_pad_moved_ms = Scheduler::NowMs();
    }
    static bool announced;
    if (!announced) {
        announced = true;
        // one line at most, never per event: proves the bridge reached the
        // kernel without letting an untrusted producer flood the log.
        SerialLogger::Log("[kld-input] pointer bridge active\r\n");
    }
    uint8_t rep[4];
    rep[0] = (uint8_t)(buttons & 0x1f);   // left, right, middle, x1, x2
    rep[1] = (uint8_t)(int8_t)clamp8(dx);
    rep[2] = (uint8_t)(int8_t)clamp8(dy); // positive down
    rep[3] = (uint8_t)(int8_t)(wheel < -1 ? -1 : wheel > 1 ? 1 : wheel);
    g_events++;
    g_sum_dx += dx;
    g_sum_dy += dy;
    hw_touchpad_ok();
    Mouse::ProcessInjectedReport(rep, 4);
}

// kurono.kld.taptest=1: a tap event carries bit 0x100. the kernel checks
// input.tap_click on every event (not once at boot), so a Settings toggle
// changes the next sample at once.
void FingerTestEntry()
{
    Scheduler::SleepMs(20000);
    SerialLogger::Log("[fingertest] start\r\n");
    for (int round = 0;; round++) {
        // 1.2 s at 1200 parts a second (30 mm/s), then a slow crawl of 1 part a report, then a flick
        static const int speed[4] = { -10, 10, -1, 30 };
        int v = speed[round & 3], n = (round & 3) == 3 ? 25 : 150, sum = 0;
        for (int i = 0; i < n; i++) { Pointer(0, 0, 0x200, v); sum += v; Scheduler::SleepMs(8); }
        Pointer(0, 0, 0x600, 0);
        if (round < 12) { SerialLogger::Log("[fingertest] sent "); SerialLogger::LogDec(sum); SerialLogger::Log("\r\n"); }
        Scheduler::SleepMs(1500);
    }
}

void TapTestEntry()
{
    Scheduler::SleepMs(2000);
    bool old = UIConfig::Int("input.tap_click", 1) != 0;
    UIConfig::SetInt("input.tap_click", 0, true);
    uint32_t r0 = AbsReports();
    PointerAbs(0x3000, 0x3000, 0x101);
    bool off_ignored = AbsReports() == r0;
    UIConfig::SetInt("input.tap_click", 1, true);
    uint32_t r1 = AbsReports();
    PointerAbs(0x4000, 0x4000, 0x101);
    bool press = AbsReports() == r1 + 1;
    PointerAbs(0x4000, 0x4000, 0x100);
    bool release = AbsReports() == r1 + 2;
    UIConfig::SetInt("input.tap_click", old ? 1 : 0, true);
    SerialLogger::Log("[kld-input] tap_click live ");
    SerialLogger::Log((off_ignored && press && release) ? "PASS" : "FAIL");
    SerialLogger::Log(off_ignored ? " off_ignored=1" : " off_ignored=0");
    SerialLogger::Log(press ? " press=1" : " press=0");
    SerialLogger::Log(release ? " release=1" : " release=0");
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kldtest=usbxhci: the container enumerates the real qemu xhci/usb-kbd and, with the
// "usbhidetest" arg, injects one boot protocol report pair on the hid device. This runner checks that
// the reports crossed the bridge and that the key edge reached InputManager's ring (g_imdbg[1] counts
// key downs queued there).
void SelfTestEntry()
{
    bool tablet = KldAuto::InputTablet();
    uint32_t base = __atomic_load_n(&g_imdbg[1], __ATOMIC_RELAXED);
    for (int i = 0; i < 180; i++) {   // up to 90 s: the hub + hid probe take a while
        if (!tablet) {
            uint32_t reports = KeyReports();
            uint32_t downs = __atomic_load_n(&g_imdbg[1], __ATOMIC_RELAXED);
            if (reports && downs > base) {
                SerialLogger::Log("[kldtest] usbhid PASS (reports=");
                SerialLogger::LogDec((int)reports);
                SerialLogger::Log(" imq=");
                SerialLogger::LogDec((int)(downs - base));
                SerialLogger::Log(")\r\n");
                for (;;) Scheduler::SleepMs(60000);
            }
        } else {
            uint32_t posts = AbsReports();
            uint32_t moved = AbsMoved();
            if (posts && moved) {
                SerialLogger::Log("[kldtest] usbtablet PASS (samples=");
                SerialLogger::LogDec((int)posts);
                SerialLogger::Log(" moved=");
                SerialLogger::LogDec((int)moved);
                SerialLogger::Log(")\r\n");
                for (;;) Scheduler::SleepMs(60000);
            }
        }
        Scheduler::SleepMs(500);
    }
    SerialLogger::Log(tablet ? "[kldtest] usbtablet FAIL (samples="
                             : "[kldtest] usbhid FAIL (reports=");
    SerialLogger::LogDec((int)(tablet ? AbsReports() : KeyReports()));
    if (tablet) {
        SerialLogger::Log(" moved=");
        SerialLogger::LogDec((int)AbsMoved());
    } else {
        SerialLogger::Log(" imq=");
        SerialLogger::LogDec((int)(__atomic_load_n(&g_imdbg[1], __ATOMIC_RELAXED) - base));
    }
    SerialLogger::Log(")\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace KldInput
// end of file.
