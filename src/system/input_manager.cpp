#include "../ui/camera_prompt.h"   // the question grabs the keys
bool g_ask_grabs_keys = true;   // kurono.ask.keys=0: keys also reach the app below
#include "../ui/kcast_picker.h"
#include "laptop_keys.h"   // system keys
#include "screen_power.h"
#include "../ui/lockscreen.h"
#include "input_manager.h"
#include "../drivers/timer.h"
#include "setup_screen.h"
#include "../ui/control_center.h"   // shell keyboard owner
#include "../kui/kui_kernel.h"   // kui key edges
#include "../ui/window_manager.h"
#include "../ui/workspaces.h"   // super+ctrl+arrows switch, overview key hook
#include "../ui/gui_lock.h"   // g_gui_lock: input drain vs the gui render
#include "../ui/wayland_server.h"
#include "../ui/clipboard_ui.h"
#include "../ui/emoji_picker.h"
#include "../ui/emoji.h"
#include "../ui/search_panel.h"
#include "../apps/terminal.h"
#include "../proc/kernel_processes.h"   // InputPoke
#include "../apps/system_settings.h"   // SystemSettings::KeyEvent
#include "../ui/magnifier.h"   // super+= / super+- / super+esc / super+alt+m
#include "../drivers/serial.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/usb.h"
#include "../fs/vfs.h"
#include "../system/screenshot.h"   // print screen key
#include "../apps/alpine_term.h"   // the alpine vm terminal takes raw keys
#include "../security/ksa.h"   // the secure desktop owns the keyboard
#include "../ui/kcast.h"        // the sharing picker is modal
#include "fault_screen.h"   // the drill holds the keyboard

KeyboardDevice InputManager::devices[8];
int InputManager::device_count = 0;
KeyLayout InputManager::current_layout = KeyLayout::QWERTY_US;
Key InputManager::last_key = KEY_UNKNOWN;
bool InputManager::last_key_pressed = false;
int InputManager::last_device_id = -1;

// event ring drop count [0] and key-downs queued [1], shown in [hb]
volatile uint32_t g_imdbg[4] = {0};

namespace {
constexpr int IM_MAX_SUBSCRIBERS = 16;
struct Subscriber {
    SubscriberId id;
    InputManager::KeyEventCallback cb;
    void* ctx;
};
Subscriber g_subs[IM_MAX_SUBSCRIBERS] = {};
SubscriberId g_next_sub_id = 1;
SubscriberId g_focus_sub = 0;

// Tiny ring of (device, key, pressed) events written from the keyboard
// callback and drained at Poll(). The callback may be invoked from an IRQ
// or from the polling tick - either way the consumer side must never block.
struct ImEvent { int device_id; Key key; bool pressed; uint8_t mods; };   // mods: Keyboard::ModBits() at the edge
constexpr int IM_EVENT_RING = 128;
ImEvent g_events[IM_EVENT_RING];
volatile uint32_t g_ev_head = 0;
volatile uint32_t g_ev_tail = 0;

bool push_event(int device_id, Key key, bool pressed) {
    uint32_t h = __atomic_load_n(&g_ev_head, __ATOMIC_RELAXED);
    uint32_t t = __atomic_load_n(&g_ev_tail, __ATOMIC_ACQUIRE);
    uint32_t next = (h + 1) % IM_EVENT_RING;
    if (next == (t % IM_EVENT_RING)) { __atomic_add_fetch(&g_imdbg[0], 1, __ATOMIC_RELAXED); return false; }
    if (pressed) __atomic_add_fetch(&g_imdbg[1], 1, __ATOMIC_RELAXED);
    g_events[h % IM_EVENT_RING] = {device_id, key, pressed, Keyboard::ModBits()};
    __atomic_store_n(&g_ev_head, next, __ATOMIC_RELEASE);
    KernelProcesses::InputPoke();   // a key: wake the input process now
    return true;
}

bool pop_event(ImEvent& out) {
    uint32_t h = __atomic_load_n(&g_ev_head, __ATOMIC_ACQUIRE);
    uint32_t t = __atomic_load_n(&g_ev_tail, __ATOMIC_RELAXED);
    if (h == t) return false;
    out = g_events[t % IM_EVENT_RING];
    __atomic_store_n(&g_ev_tail, (t + 1) % IM_EVENT_RING, __ATOMIC_RELEASE);
    return true;
}

void dispatch_to_focus(int device_id, Key key, bool pressed) {
    SubscriberId target = __atomic_load_n(&g_focus_sub, __ATOMIC_ACQUIRE);
    if (target == 0) return;
    for (int i = 0; i < IM_MAX_SUBSCRIBERS; i++) {
        if (g_subs[i].id == target && g_subs[i].cb) {
            g_subs[i].cb(g_subs[i].ctx, device_id, key, pressed);
            return;
        }
    }
    // Focused subscriber vanished mid-stream - drop the event silently rather
    // than crash. The next Subscribe() / SetFocus() reattaches routing.
}
} // namespace

static uint32_t g_hold_ms = 0, g_hold_until = 0;
void InputManager::SetTestHold(uint32_t ms) { g_hold_ms = ms; }

// discard queued key edges at both ends of the ksa modal. the prompt reads raw scancodes itself,
// but the driver also queues every edge, and nothing drains it during the modal; the Enter that
// approved the dialog then replayed into the focused app. count every esc press, usb or ps/2.
static volatile uint32_t g_esc_presses = 0;
static volatile uint32_t g_nav_presses[4];

// the driver's key edges come in here: enqueue only, never block.
static void im_driver_key(Key k, char c, bool p) {
    if (p && k == KEY_ESC) __atomic_fetch_add(&g_esc_presses, 1u, __ATOMIC_RELAXED);
    (void)c;
    push_event(0, k, p);
    if (p) ScreenPower::NoteInput();
}
uint32_t InputManager::EscPresses() { return __atomic_load_n(&g_esc_presses, __ATOMIC_RELAXED); }
uint32_t InputManager::NavPresses(int dir) {
    if (dir < 0 || dir > 3) return 0;
    return __atomic_load_n(&g_nav_presses[dir], __ATOMIC_RELAXED);
}

void InputManager::DiscardPendingKeys() {
    ImEvent dropped;
    while (pop_event(dropped)) {}
}

int InputManager::PendingKeyCount() {
    uint32_t h = __atomic_load_n(&g_ev_head, __ATOMIC_ACQUIRE);
    uint32_t t = __atomic_load_n(&g_ev_tail, __ATOMIC_ACQUIRE);
    return (int)((h + IM_EVENT_RING - t) % IM_EVENT_RING);
}

bool InputManager::QueueTestKey(Key key, bool pressed) {
    if (pressed) ScreenPower::NoteInput();
    return push_event(-1, key, pressed);
}

// super+/ edge -> the desktop frame (one pending request).
static volatile bool g_open_shortcuts_req = false;
bool InputManager::TakeOpenShortcutsRequest() {
    return __atomic_exchange_n(&g_open_shortcuts_req, false, __ATOMIC_ACQ_REL);
}

// super+space edge -> the desktop frame opens the search panel.
static volatile bool g_open_search_req = false;
bool InputManager::TakeSearchRequest() {
    return __atomic_exchange_n(&g_open_search_req, false, __ATOMIC_ACQ_REL);
}

// alt+f4 edge -> the desktop frame closes the focused window.
static volatile bool g_close_window_req = false;
bool InputManager::TakeCloseWindowRequest() {
    return __atomic_exchange_n(&g_close_window_req, false, __ATOMIC_ACQ_REL);
}

static bool im_streq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a != *b) return false;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static void im_append_dec(char* dst, int& pos, int max_len, int val) {
    if (val == 0) {
        if (pos < max_len - 1) dst[pos++] = '0';
        dst[pos] = 0;
        return;
    }
    char rev[12];
    int ri = 0;
    while (val > 0 && ri < 11) {
        rev[ri++] = (char)('0' + (val % 10));
        val /= 10;
    }
    while (ri > 0 && pos < max_len - 1) dst[pos++] = rev[--ri];
    dst[pos] = 0;
}

static int FindDeviceByName(const char* name) {
    for (int i = 0; i < InputManager::GetDeviceCount(); i++) {
        KeyboardDevice* dev = InputManager::GetDevice(i);
        if (dev && im_streq(dev->name, name)) return i;
    }
    return -1;
}

static void SyncUSBHIDDevices() {
    if (!USB::IsDetected()) return;

    int usb_count = USB::GetDeviceCount();
    for (int i = 0; i < usb_count; i++) {
        const USBDeviceInfo* usb_dev = USB::GetDevice(i);
        if (!usb_dev || !usb_dev->connected) continue;

        // hid class keyboard devices (boot keyboard protocol 0x03:0x01)
        bool is_hid = (usb_dev->dev_class == 0x03);
        if (!is_hid) continue;

        char name[64];
        int pos = 0;
        const char* prefix = "USB HID Keyboard P";
        while (prefix[pos] && pos < 63) {
            name[pos] = prefix[pos];
            pos++;
        }
        im_append_dec(name, pos, 64, usb_dev->port);

        int existing = FindDeviceByName(name);
        if (existing < 0) {
            int id = InputManager::RegisterDevice(name, DeviceType::USB);
            if (id >= 0) InputManager::SetDeviceStatus(id, true);
        } else {
            InputManager::SetDeviceStatus(existing, true);
        }
    }
}

void InputManager::Init() {
    device_count = 0;
    for (int i = 0; i < IM_MAX_SUBSCRIBERS; i++) g_subs[i] = {};
    g_next_sub_id = 1;
    g_focus_sub = 0;
    g_ev_head = g_ev_tail = 0;

    RegisterDevice("Standard PS/2 Keyboard", DeviceType::PS2);
    SyncUSBHIDDevices();

    SerialLogger::Log("InputManager: Initialized\r\n");

    // the keyboard callback only queues the event and must never block. a synchronous
    // VFS write inside the keyboard IRQ path stalls input under any filesystem load.
    Keyboard::SetCallback(im_driver_key);
}

void InputManager::Poll() {
    // the gui kls step drains key edges onto the routing fabric: wayland, wm, kui windows
    // and setup. it runs under kls and takes the gui lock that rendering holds, recursively per cpu.
    GuiLockGuard _guig;
    // safety net: the desktop is running, so the driver's keys have to come here. a screen that
    // borrowed the keyboard and kept it would leave every app deaf for the whole session
    if (__builtin_expect(Keyboard::GetCallback() != im_driver_key, 0) && !FaultScreen::Drilling()) {
        SerialLogger::Log("[input] the keyboard was not given back, taking it: callback 0x");
        SerialLogger::LogHex((uint64_t)(uintptr_t)Keyboard::GetCallback());
        SerialLogger::Log("\r\n");
        Keyboard::SetCallback(im_driver_key);
    }
    // Keyboard::Poll() and Mouse::Poll() are not called here: InputProcessEntry already
    // polls both devices directly each tick, and a second poll would double the 8042 status
    // reads and vmware backdoor probes. this only drains the event ring.

    // keys forwarded to a wayland window; released if focus leaves it.
    TerminalApp::PtyPoll();   // hang up a pty session whose window was closed
    static bool s_wl_down[KEY_WAKE + 1] = {};
    static int  s_wl_win = -1;
    Window* fw = WindowManager::GetFocusedWindow();
    int wl_win = (fw && fw->state != WIN_CLOSED && WaylandServer::IsWaylandWindow(fw->id)) ? fw->id : -1;
    if (wl_win != s_wl_win) {
        for (int k = 1; k <= (int)KEY_WAKE; k++)
            if (s_wl_down[k]) { WaylandServer::ForwardKey(k, false, 0); s_wl_down[k] = false; }
        s_wl_win = wl_win;
    }

    // a ksa prompt owns the keyboard: its typed password must never reach the
    // focused app (a pty terminal running claude got every keystroke). drop the
    // edges instead of queueing them, or they replay into the app once the
    // prompt closes, and release whatever the wayland client thinks is held.
    // the same while the screen is off: the key that wakes it does nothing else.
    if (KSA::SecureDesktopActive() || ScreenPower::IsOff()) {
        for (int k = 1; k <= (int)KEY_WAKE; k++)
            if (s_wl_down[k]) { WaylandServer::ForwardKey(k, false, 0); s_wl_down[k] = false; }
        ImEvent dropped;
        while (pop_event(dropped)) {}
        SyncUSBHIDDevices();
        return;
    }

    // the camera and microphone question too: Tab and Enter that answer it went
    // on to firefox, which moved its focus to a toolbar button and pressed it.
    if (g_ask_grabs_keys && CameraPrompt::QuestionActive()) {
        for (int k = 1; k <= (int)KEY_WAKE; k++)
            if (s_wl_down[k]) { WaylandServer::ForwardKey(k, false, 0); s_wl_down[k] = false; }
        ImEvent dropped;
        while (pop_event(dropped)) {}
        SyncUSBHIDDevices();
        return;
    }

    // the screen sharing picker owns the keyboard while it is open: nothing it
    // types reaches an app or a wayland client.
    if (KCast::PickerActive()) {
        for (int k = 1; k <= (int)KEY_WAKE; k++)
            if (s_wl_down[k]) { WaylandServer::ForwardKey(k, false, 0); s_wl_down[k] = false; }
        ImEvent dropped;
        while (pop_event(dropped)) KCast::HandleKey((int)dropped.key, dropped.pressed);
        SyncUSBHIDDevices();
        return;
    }

    // kurono.kbd.hold=300 (test only): keys pile up as behind a held gui
    if (g_hold_ms) {
        const uint32_t now = Timer::GetRealMs();
        if (!PendingKeyCount()) g_hold_until = 0;
        else if (!g_hold_until) { g_hold_until = now + g_hold_ms; return; }
        else if ((int32_t)(now - g_hold_until) < 0) return;
        else g_hold_until = 0;
    }

    // Drain pending key events onto the routing fabric.
    ImEvent ev;
    struct MomentEnd { ~MomentEnd() { Keyboard::SetMomentBits(-1); } } moment_end;
    while (pop_event(ev)) {
        Keyboard::SetMomentBits(ev.mods);   // everything below sees this key's own moment
        last_key = ev.key;
        last_key_pressed = ev.pressed;
        last_device_id = ev.device_id;
        // mute / volume / brightness / wi-fi keys belong to the system.
        if (LaptopKeys::Handle(ev.key, ev.pressed)) continue;
        if (ev.pressed) OnKeyDown(ev.device_id, ev.key);
        else            OnKeyUp(ev.device_id, ev.key);
        // modifiers from the event stream itself, not the driver's latest state,
        // so queued events keep their own shift/ctrl.
        static bool s_held[KEY_WAKE + 1] = {};
        int k = (int)ev.key;
        bool was_held = (k > 0 && k <= (int)KEY_WAKE) ? s_held[k] : false;   // auto-repeat check
        if (k > 0 && k <= (int)KEY_WAKE) s_held[k] = ev.pressed;
        if (ev.pressed && !was_held) {
            if (k == (int)KEY_LEFT) __atomic_fetch_add(&g_nav_presses[0], 1u, __ATOMIC_RELAXED);
            else if (k == (int)KEY_RIGHT) __atomic_fetch_add(&g_nav_presses[1], 1u, __ATOMIC_RELAXED);
            else if (k == (int)KEY_UP) __atomic_fetch_add(&g_nav_presses[2], 1u, __ATOMIC_RELAXED);
            else if (k == (int)KEY_DOWN) __atomic_fetch_add(&g_nav_presses[3], 1u, __ATOMIC_RELAXED);
        }
        // the setup covers the desktop: no key press reaches the windows under
        // it (releases still go, so nothing stays held down)
        if (ev.pressed && SetupScreen::IsOpen()) { SetupScreen::KeyEvent(k); continue; }
        // the lock screen reads its password from the keyboard itself. nothing it
        // is typed may reach the terminal, window or shortcut behind it.
        if (ev.pressed && LockScreen::IsUp()) continue;
        // an open control center owns every key edge (its own focus/wifi field).
        if (ControlCenter::HandleKeyEvent(k, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                          s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                                          s_held[KEY_LALT] || s_held[KEY_RALT], ev.pressed))
            continue;
        // the emoji picker (super+.) owns the keyboard while it is open
        if (EmojiPicker::IsOpen()) {
            if (ev.pressed && !was_held && k == (int)KEY_PERIOD && (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
                EmojiPicker::Request();
                continue;
            }
            if (EmojiPicker::KeyEvent(k, ev.pressed, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                      s_held[KEY_LCTRL] || s_held[KEY_RCTRL], s_held[KEY_LALT] || s_held[KEY_RALT]))
                continue;
        }
        // the search panel (super+space) owns the keyboard while it is open: the edges are queued for
        // the desktop frame, nothing reaches the app behind it, not even super+v or super+d.
        if (SearchPanel::IsOpen() &&
            SearchPanel::KeyEvent(k, ev.pressed, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                  s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                                  s_held[KEY_LALT] || s_held[KEY_RALT]))
            continue;
        // the workspace overview owns the keyboard while open, including typematic repeats, so a held
        // Super+Tab cannot toggle it or reach the app. the sharing picker owns every key while it asks.
        if (KCastPicker::IsOpen()) {
            if (!(ev.pressed && was_held)) KCastPicker::Key(k, ev.pressed, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                                            s_held[KEY_LCTRL] || s_held[KEY_RCTRL], s_held[KEY_LALT] || s_held[KEY_RALT]);
            continue;
        }
        {
            bool ov_repeat = ev.pressed && was_held;
            if (ov_repeat) {
                if (Workspaces::OverviewOpen()) continue;
            } else if (Workspaces::OverviewKey(k, ev.pressed,
                                    s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                    s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                                    s_held[KEY_LALT] || s_held[KEY_RALT],
                                    s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
                continue;
            }
        }
        // super+arrows snap the focused window. the press is seen here, a frame that polls the
        // keyboard can miss a short one.
        if (ev.pressed && !was_held && (s_held[KEY_LSUPER] || s_held[KEY_RSUPER]) &&
            !(s_held[KEY_LCTRL] || s_held[KEY_RCTRL]) &&
            (k == (int)KEY_LEFT || k == (int)KEY_RIGHT || k == (int)KEY_UP || k == (int)KEY_DOWN)) {
            WindowManager::QueueSnap(k == (int)KEY_LEFT ? 0 : k == (int)KEY_RIGHT ? 1 : k == (int)KEY_UP ? 2 : 3);
            continue;
        }
        // super+ctrl+left and super+ctrl+right switch the workspace. with shift, the
        // focused window goes along too. these keys are consumed before any app sees the arrows.
        if (ev.pressed && !was_held &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER]) &&
            (s_held[KEY_LCTRL] || s_held[KEY_RCTRL]) &&
            (k == (int)KEY_LEFT || k == (int)KEY_RIGHT)) {
            bool shift = s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT];
            bool right = (k == (int)KEY_RIGHT);
            if (shift) { if (right) Workspaces::MoveFocusedNext(); else Workspaces::MoveFocusedPrev(); }
            else       { if (right) Workspaces::Next(); else Workspaces::Prev(); }
            continue;
        }
        // super+v: clipboard history. the key press never reaches the app; while the panel is
        // open it owns the keyboard.
        if (ev.pressed && !was_held && k == (int)KEY_V &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            ClipboardUI::Request();
            continue;
        }
        if (ClipboardUI::IsOpen() &&
            ClipboardUI::KeyEvent(k, ev.pressed, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                  s_held[KEY_LCTRL] || s_held[KEY_RCTRL], s_held[KEY_LALT] || s_held[KEY_RALT]))
            continue;
        // super+d: show desktop. consumed so the focused app never sees it.
        if (ev.pressed && !was_held && k == (int)KEY_D &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            WindowManager::ToggleShowDesktop();
            continue;
        }
        // super+l: lock. the gui loop shows the lock screen.
        if (ev.pressed && !was_held && k == (int)KEY_L &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            ScreenPower::RequestLock();
            continue;
        }
        // super+f5 / super+f6: brightness, for keyboards whose own brightness
        // keys only the firmware sees.
        if ((k == (int)KEY_F5 || k == (int)KEY_F6) &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            LaptopKeys::Handle(k == (int)KEY_F5 ? KEY_BRIGHTNESSDOWN : KEY_BRIGHTNESSUP, ev.pressed);
            continue;
        }
        // super+/: open Settings on the keyboard shortcuts page. the desktop
        // frame makes the window (this is the input thread).
        if (ev.pressed && !was_held && k == (int)KEY_SLASH &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            g_open_shortcuts_req = true;
            Graphics::MarkUIDirty();
            continue;
        }
        // magnifier: super+= / super+- zoom (and start it), super+esc turns it
        // off, super+alt+m toggles. consumed so apps never see them.
        if (ev.pressed && !was_held && (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            if (k == (int)KEY_EQUAL || k == (int)KEY_KP_ADD) { Magnifier::ZoomStep(1); continue; }
            if (k == (int)KEY_MINUS || k == (int)KEY_KP_SUBTRACT) { Magnifier::ZoomStep(-1); continue; }
            if (k == (int)KEY_ESC && Magnifier::IsOn()) { Magnifier::SetOn(false); continue; }
            if (k == (int)KEY_M && (s_held[KEY_LALT] || s_held[KEY_RALT])) { Magnifier::Toggle(); continue; }
        }
        // super+.: the emoji picker. the desktop frame opens it
        if (ev.pressed && !was_held && k == (int)KEY_PERIOD && Emoji::Enabled() &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            EmojiPicker::Request();
            continue;
        }
        // super+space: universal search. the desktop frame opens the panel.
        if (ev.pressed && !was_held && k == (int)KEY_SPACE &&
            (s_held[KEY_LSUPER] || s_held[KEY_RSUPER])) {
            g_open_search_req = true;
            Graphics::MarkUIDirty();
            continue;
        }
        // alt+f4: close the focused window like its red button does. the press and
        // the release are both kept from the app. ctrl+alt+f4 stays the console
        // switch.
        {
            static bool s_f4_ours = false;
            if (k == (int)KEY_F4) {
                if (ev.pressed && !was_held)
                    s_f4_ours = (s_held[KEY_LALT] || s_held[KEY_RALT]) &&
                                !s_held[KEY_LCTRL] && !s_held[KEY_RCTRL];
                if (s_f4_ours) {
                    if (ev.pressed && !was_held) { g_close_window_req = true; Graphics::MarkUIDirty(); }
                    if (!ev.pressed) s_f4_ours = false;
                    continue;
                }
            }
        }
        // print screen belongs to the desktop: the whole screen, shift+print the
        // focused window. the capture itself runs on the desktop frame.
        if (k == (int)KEY_PRINTSCREEN) {
            if (ev.pressed && !was_held)
                Screenshot::Request(s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT]);
            continue;
        }
        // arrows step an open switcher too, like tab and shift+tab.
        if (ev.pressed && WindowManager::IsTabSwitcherOpen() &&
            (k == (int)KEY_LEFT || k == (int)KEY_RIGHT)) {
            WindowManager::AltTabStep(k == (int)KEY_LEFT);
            continue;
        }
        // alt+tab drives the live switcher. tab steps are consumed; releasing
        // alt commits the selection. esc cancels.
        if (k == (int)KEY_TAB && (s_held[KEY_LALT] || s_held[KEY_RALT])) {
            if (ev.pressed && !was_held)
                WindowManager::AltTabStep(s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT]);
            continue;
        }
        if (ev.pressed && !was_held && k == (int)KEY_ESC &&
            WindowManager::IsTabSwitcherOpen()) {
            WindowManager::AltTabCancel();
            continue;
        }
        if (!ev.pressed && was_held && (k == (int)KEY_LALT || k == (int)KEY_RALT) &&
            WindowManager::IsTabSwitcherOpen()) {
            WindowManager::AltTabFinish();
        }
        // a terminal running a pty program gets raw key events (arrows, ctrl, alt)
        if (ev.pressed)
            TerminalApp::PtyKeyEvent(k, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                     s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                                     s_held[KEY_LALT] || s_held[KEY_RALT]);
        if (ev.pressed)
            AlpineTerminal::KeyEvent(k, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                     s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                                     s_held[KEY_LALT] || s_held[KEY_RALT]);
        // a focused kui window takes the keys the char queue never carries, and key ups
        KuiKernel::KeyEvent(k, ev.pressed, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                            s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                            s_held[KEY_LALT] || s_held[KEY_RALT]);
        // settings takes arrows / esc / tab / paging when it has focus
        if (ev.pressed)
            SystemSettings::KeyEvent(k, s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT],
                                     s_held[KEY_LCTRL] || s_held[KEY_RCTRL],
                                     s_held[KEY_LALT] || s_held[KEY_RALT]);
        // raw key edges -> the focused wayland client (gtk reads evdev keys).
        // alt+tab belongs to the desktop, not to the wayland app under it
        bool alt_tab_key = (k == (int)KEY_TAB) && (s_held[KEY_LALT] || s_held[KEY_RALT]);
        if (wl_win >= 0 && !alt_tab_key) {
            uint32_t mods = 0;
            if (s_held[KEY_LSHIFT] || s_held[KEY_RSHIFT]) mods |= WaylandServer::WL_MOD_SHIFT;
            if (s_held[KEY_LCTRL]  || s_held[KEY_RCTRL])  mods |= WaylandServer::WL_MOD_CTRL;
            if (s_held[KEY_LALT]   || s_held[KEY_RALT])   mods |= WaylandServer::WL_MOD_ALT;
            if (s_held[KEY_LSUPER] || s_held[KEY_RSUPER]) mods |= WaylandServer::WL_MOD_META;
            WaylandServer::ForwardKey(k, ev.pressed, mods);
            if (k > 0 && k <= (int)KEY_WAKE) s_wl_down[k] = ev.pressed;
        }
    }

    SyncUSBHIDDevices();
}

SubscriberId InputManager::Subscribe(KeyEventCallback cb, void* ctx) {
    if (!cb) return 0;
    for (int i = 0; i < IM_MAX_SUBSCRIBERS; i++) {
        if (g_subs[i].id == 0) {
            SubscriberId id = g_next_sub_id++;
            if (id == 0) id = g_next_sub_id++; // skip the sentinel
            g_subs[i].id = id;
            g_subs[i].cb = cb;
            g_subs[i].ctx = ctx;
            return id;
        }
    }
    return 0;
}

void InputManager::Unsubscribe(SubscriberId id) {
    if (id == 0) return;
    for (int i = 0; i < IM_MAX_SUBSCRIBERS; i++) {
        if (g_subs[i].id == id) {
            g_subs[i] = {};
            // Clearing focus on unsubscribe prevents the next routed key
            // from being delivered to a stale slot.
            SubscriberId cur = __atomic_load_n(&g_focus_sub, __ATOMIC_RELAXED);
            if (cur == id) __atomic_store_n(&g_focus_sub, (SubscriberId)0, __ATOMIC_RELEASE);
            return;
        }
    }
}

void InputManager::SetFocus(SubscriberId id) {
    if (id != 0) {
        bool exists = false;
        for (int i = 0; i < IM_MAX_SUBSCRIBERS; i++) {
            if (g_subs[i].id == id) { exists = true; break; }
        }
        if (!exists) return;
    }
    __atomic_store_n(&g_focus_sub, id, __ATOMIC_RELEASE);
}

SubscriberId InputManager::GetFocus() {
    return __atomic_load_n(&g_focus_sub, __ATOMIC_ACQUIRE);
}

int InputManager::RegisterDevice(const char* name, DeviceType type) {
    if (device_count >= 8) return -1;
    int id = device_count++;
    KeyboardDevice* dev = &devices[id];
    
    int i=0; while(name[i] && i<63) { dev->name[i]=name[i]; i++; } dev->name[i]=0;
    dev->type = type;
    dev->connected = true;
    dev->id = id;
    
    SerialLogger::Log("InputManager: Registered "); SerialLogger::Log(name); SerialLogger::Log("\r\n");
    return id;
}

void InputManager::SetDeviceStatus(int id, bool connected) {
    if (id >= 0 && id < device_count) {
        devices[id].connected = connected;
    }
}

int InputManager::GetDeviceCount() { return device_count; }
KeyboardDevice* InputManager::GetDevice(int index) { 
    if (index >= 0 && index < device_count) return &devices[index];
    return nullptr;
}

void InputManager::SetLayout(KeyLayout layout) {
    current_layout = layout;
    SerialLogger::Log("InputManager: Layout changed\r\n");
}

KeyLayout InputManager::GetLayout() { return current_layout; }

const char* InputManager::GetLayoutName() {
    switch(current_layout) {
        case KeyLayout::QWERTY_US: return "US (QWERTY)";
        case KeyLayout::QWERTZ_DE: return "DE (QWERTZ)";
        case KeyLayout::AZERTY_FR: return "FR (AZERTY)";
        default: return "Unknown";
    }
}

char InputManager::MapKey(Key key) {
    // keyboard::keytochar already applies the keyboard layout. if this code swaps
    // keys before it calls keytochar, the layout is applied twice: q is swapped to a,
    // and keytochar(a) gives the wrong character. this path is only kept for legacy or
    // special uses.
    
    // fix: mapkey should just call keytochar with the raw key, 
    // relying on keytochar to do the mapping.
    
    const KeyboardState state = Keyboard::Moment();
    return Keyboard::KeyToChar(key, state.shift, state.caps_lock);
}

void InputManager::OnKeyDown(int device_id, Key key) {
    last_key = key;
    last_key_pressed = true;
    last_device_id = device_id;
    // /input.log append. this is process context (Poll or the boot self-test),
    // never the irq path, and the ramdisk write is bounded to 16k, so it can
    // not stall the interrupt-time capture. the boot self-test reads this
    // back to prove both device ids reach the routing layer.
    {
        FileNode* f = VFS::Open("/input.log");
        if (f) {
            char msg[48];
            int n = 0;
            const char* p = "KEY DEV:";
            while (*p && n < 40) msg[n++] = *p++;
            int v = device_id < 0 ? 0 : device_id;
            char rev[8];
            int rn = 0;
            if (v == 0) rev[rn++] = '0';
            while (v > 0 && rn < 7) { rev[rn++] = (char)('0' + (v % 10)); v /= 10; }
            while (rn > 0 && n < 44) msg[n++] = rev[--rn];
            const char* m = " CHAR:";
            while (*m && n < 44) msg[n++] = *m++;
            const KeyboardState st = Keyboard::Moment();
            char c = Keyboard::KeyToChar(key, st.shift, st.caps_lock);
            msg[n++] = (c >= 32 && c <= 126) ? c : '?';
            msg[n++] = '\n';
            VFS::Write(f, f->size, (uint32_t)n, (uint8_t*)msg);
        }
    }
    dispatch_to_focus(device_id, key, true);
}

void InputManager::OnKeyUp(int device_id, Key key) {
    last_key = key;
    last_key_pressed = false;
    last_device_id = device_id;
    dispatch_to_focus(device_id, key, false);
}
