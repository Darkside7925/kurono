#include "../system/key_layouts.h"   // settings keyboard layout
#include "../system/osd.h"            // lock-key indicators
#include "../system/error_screen.h"   // the error screen takes typed chars
#include "keyboard.h"
#include "../proc/scheduler.h"
#include "usb.h"
#include "hwinfo.h"   // input event counters for the boot log
#include "serial.h"
#include "audio.h"
#include "timer.h"
#include "../hal/hal.h"
#include "../system/input_manager.h" // include inputmanager for layouts
#include "../system/vconsole.h"

KeyboardState Keyboard::state = {false, false, false, false, false, false, false, {0}};
bool Keyboard::e0_prefix = false;
uint8_t Keyboard::head = 0;
uint8_t Keyboard::tail = 0;
char Keyboard::buf[256];
static uint8_t g_buf_mods[256];          // ModBits() beside each queued character
static volatile int g_moment_bits = -1;
static uint8_t g_char_bits = 0;
static bool g_moment_on = true;
Keyboard::KeyCallback Keyboard::callback = nullptr;
bool Keyboard::keys[256] = {0};
bool Keyboard::prev_keys[256] = {0};
static uint8_t usb_prev_reports[64][8] = {{0}};
static bool set2_break_prefix = false;
static bool g_set1_expected = false;   // controller translation was programmed

// input-path loss counters, printed by the [hb] heartbeat
//  0 enqueue drops  1 max ms between polls  2 max bytes drained in one poll
//  3 chars enqueued 4 callback key-downs    5 irq1 drains
volatile uint32_t g_kbdbg[8] = {0};
// nonzero while a command/ack exchange reads port 0x60 itself: the irq1 handler
// must not steal the ack.
static volatile int g_kb_irq_hold = 0;

// Single-byte controller responses that arrive after init commands and must
// not be re-interpreted as scancodes.
static constexpr uint8_t KB_RESP_ACK = 0xFA;
static constexpr uint8_t KB_RESP_NAK = 0xFE;
static constexpr uint8_t KB_RESP_BAT_OK = 0xAA;
static constexpr uint8_t KB_RESP_BAT_FAIL = 0xFC;
static constexpr uint8_t KB_RESP_ECHO = 0xEE;
// Pause makes 8 bytes E1 1D 45 E1 9D C5. We collapse the entire sequence.
static constexpr uint8_t KB_PREFIX_PAUSE = 0xE1;
static uint8_t g_pause_seq_remaining = 0;

// Active scancode set. Set 1 on real hardware via translation; set 2 inside
// some BIOS configurations / certain laptop ECs. We detect adaptively: a
// raw 0xF0 break prefix only exists in set 2.
static ScancodeSet g_active_set = ScancodeSet::SET1;

// Software typematic. Hardware repeat is unreliable across firmware paths
// (we skip the programming step during init). We synthesize key repeat at
// Poll-time using a stopwatch per held key.
static constexpr uint32_t TYPEMATIC_DELAY_MS = 250;
static constexpr uint32_t TYPEMATIC_PERIOD_MS = 33;  // ~30 Hz
static bool g_typematic_enabled = true;
static Key g_repeat_key = KEY_UNKNOWN;
static char g_repeat_char = 0;
static uint32_t g_repeat_start_ms = 0;
static uint32_t g_repeat_next_ms = 0;

// accessibility state
static bool     g_sticky_enabled  = false;
static uint32_t g_slow_keys_ms    = 0;   // require key held >= ms
static uint32_t g_bounce_keys_ms  = 0;   // ignore repeat within ms
static bool     g_screen_reader   = false;
static uint32_t g_last_press_ms[256] = {0};
static uint32_t g_press_start_ms[256] = {0};
// sticky modifier latches: stay "on" until next non-modifier key
static bool g_latch_shift = false;
static bool g_latch_ctrl  = false;
static bool g_latch_alt   = false;
static bool g_latch_super = false;

void Keyboard::SetStickyKeys(bool enabled){ g_sticky_enabled = enabled;
    if(!enabled){ g_latch_shift = g_latch_ctrl = g_latch_alt = g_latch_super = false; } }
void Keyboard::SetSlowKeys(uint32_t hold_ms){ g_slow_keys_ms = hold_ms; }
void Keyboard::SetBounceKeys(uint32_t bounce_ms){ g_bounce_keys_ms = bounce_ms; }
void Keyboard::SetScreenReader(bool enabled){ g_screen_reader = enabled; }
bool Keyboard::GetScreenReader(){ return g_screen_reader; }
void Keyboard::Announce(const char* msg){
    if(!g_screen_reader || !msg) return;
    SerialLogger::Log("[a11y] "); SerialLogger::Log(msg); SerialLogger::Log("\r\n");
    Audio::Beep(880, 60);
}

static bool g_kb_test_io = false;
static bool g_kb_test_out_full = false;
static bool g_kb_test_expect_ccb = false;
static uint8_t g_kb_test_ccb = 0, g_kb_test_ccb_mask = 0xFF, g_kb_test_out = 0;

static uint8_t kb_in(uint16_t p) {
    if (g_kb_test_io) {
        if (p == 0x64) return (uint8_t)(g_kb_test_out_full ? 0x01 : 0x00);
        if (p == 0x60) {
            g_kb_test_out_full = false;
            return g_kb_test_out;
        }
        return 0;
    }
    uint8_t r;
    __asm__ __volatile__("inb %1, %0" : "=a"(r) : "Nd"(p));
    return r;
}

static void kb_out(uint16_t p, uint8_t v) {
    if (g_kb_test_io) {
        if (p == 0x64) {
            if (v == 0x20) {
                g_kb_test_out = g_kb_test_ccb;
                g_kb_test_out_full = true;
            } else if (v == 0x60) {
                g_kb_test_expect_ccb = true;
            } else if (v == 0xAE) {
                g_kb_test_expect_ccb = false;
            }
        } else if (p == 0x60) {
            if (g_kb_test_expect_ccb) {
                g_kb_test_ccb = (uint8_t)((g_kb_test_ccb & ~g_kb_test_ccb_mask) |
                                          (v & g_kb_test_ccb_mask));
                g_kb_test_expect_ccb = false;
            } else {
                g_kb_test_out = 0xFA;
                g_kb_test_out_full = true;
            }
        }
        return;
    }
    __asm__ __volatile__("outb %0, %1" : : "a"(v), "Nd"(p));
}

static bool kb_wait_input_empty(int timeout = 100000) {
    while ((kb_in(0x64) & 0x02) && timeout-- > 0) {}
    return timeout > 0;
}

static bool kb_wait_output_full(int timeout = 100000) {
    while (!(kb_in(0x64) & 0x01) && timeout-- > 0) {}
    return timeout > 0;
}

// write the controller command byte and confirm the translation bit reads back:
// firmware that ignores it sends set 2 and needs the fallback path.
static bool kb_write_ccb(uint8_t ccb) {
    if (!kb_wait_input_empty()) return false;
    kb_out(0x64, 0x60);
    if (!kb_wait_input_empty()) return false;
    kb_out(0x60, ccb);
    if (!kb_wait_input_empty()) return false;
    kb_out(0x64, 0x20);
    if (!kb_wait_output_full()) return false;
    return (kb_in(0x60) & 0x40) != 0;
}

static void kb_flush_output(int max_reads = 256) {
    while (max_reads-- > 0 && (kb_in(0x64) & 0x01)) {
        (void)kb_in(0x60);
    }
}

static bool usb_report_contains(const uint8_t* report, uint8_t usage) {
    for (int i = 2; i < 8; i++) {
        if (report[i] == usage) return true;
    }
    return false;
}

static Key usb_hid_usage_to_key(uint8_t usage) {
    if (usage >= 0x04 && usage <= 0x1D) {
        return (Key)(KEY_A + (usage - 0x04));
    }
    switch (usage) {
        case 0x1E: return KEY_1;
        case 0x1F: return KEY_2;
        case 0x20: return KEY_3;
        case 0x21: return KEY_4;
        case 0x22: return KEY_5;
        case 0x23: return KEY_6;
        case 0x24: return KEY_7;
        case 0x25: return KEY_8;
        case 0x26: return KEY_9;
        case 0x27: return KEY_0;
        case 0x28: return KEY_ENTER;
        case 0x29: return KEY_ESC;
        case 0x2A: return KEY_BACKSPACE;
        case 0x2B: return KEY_TAB;
        case 0x2C: return KEY_SPACE;
        case 0x2D: return KEY_MINUS;
        case 0x2E: return KEY_EQUAL;
        case 0x2F: return KEY_LBRACKET;
        case 0x30: return KEY_RBRACKET;
        case 0x31: return KEY_BACKSLASH;
        case 0x33: return KEY_SEMICOLON;
        case 0x34: return KEY_QUOTE;
        case 0x35: return KEY_GRAVE;
        case 0x36: return KEY_COMMA;
        case 0x37: return KEY_PERIOD;
        case 0x38: return KEY_SLASH;
        case 0x39: return KEY_CAPSLOCK;
        // function row, print screen, scroll lock, pause: a usb keyboard never
        // produced these, so f12 and print screen did nothing on one.
        case 0x3A: return KEY_F1;  case 0x3B: return KEY_F2;  case 0x3C: return KEY_F3;
        case 0x3D: return KEY_F4;  case 0x3E: return KEY_F5;  case 0x3F: return KEY_F6;
        case 0x40: return KEY_F7;  case 0x41: return KEY_F8;  case 0x42: return KEY_F9;
        case 0x43: return KEY_F10; case 0x44: return KEY_F11; case 0x45: return KEY_F12;
        case 0x46: return KEY_PRINTSCREEN;
        case 0x47: return KEY_SCROLLLOCK;
        case 0x48: return KEY_PAUSE;
        // keypad num lock / clear: the lock-key indicator needs the key edge.
        case 0x53: return KEY_NUMLOCK;
        // navigation / editing cluster: the boot keyboard reports these usages too, and
        // without them page up/down never reached the terminal on a usb keyboard.
        case 0x49: return KEY_INSERT;
        case 0x4A: return KEY_HOME;
        case 0x4B: return KEY_PAGEUP;
        case 0x4C: return KEY_DELETE;
        case 0x4D: return KEY_END;
        case 0x4E: return KEY_PAGEDOWN;
        case 0x4F: return KEY_RIGHT;
        case 0x50: return KEY_LEFT;
        case 0x51: return KEY_DOWN;
        case 0x52: return KEY_UP;
        // keyboard-page volume usages some usb keyboards send
        case 0x7F: return KEY_MUTE;
        case 0x80: return KEY_VOLUMEUP;
        case 0x81: return KEY_VOLUMEDOWN;
        case 0xE8: return KEY_PLAYPAUSE;   // not on the keyboard page: usb.cpp sends headphone buttons so
        default: return KEY_UNKNOWN;
    }
}

// boot-time 8042 facts for the one-shot [kbdiag] log: [0] command byte readable,
// [1] the byte, [2] keyboard answered the enable command, [3] its reply (0xFA = ack)
volatile uint32_t g_kbdiag_init[4] = {0, 0, 0, 0};

void Keyboard::Init() {
    for(int i=0; i<256; i++) { keys[i] = false; prev_keys[i] = false; }
    state = {false, false, false, false, false, false, false, {0}};
    e0_prefix = false;
    set2_break_prefix = false;
    head = tail = 0;
    g_pause_seq_remaining = 0;
    g_repeat_key = KEY_UNKNOWN;
    g_repeat_char = 0;
    g_repeat_start_ms = 0;
    g_repeat_next_ms = 0;
    g_active_set = ScancodeSet::SET1;
    
    SerialLogger::Log("Keyboard: Initializing Enhanced Driver...\r\n");
    SerialLogger::Log("Keyboard: Using compatibility init path\r\n");

    kb_flush_output();

    bool have_ccb = false;
    uint8_t ccb = 0;
    if (kb_wait_input_empty()) {
        kb_out(0x64, 0x20);
        if (kb_wait_output_full()) {
            ccb = kb_in(0x60);
            have_ccb = true;
        }
    }

    g_set1_expected = false;
    if (have_ccb) {
        ccb |= 0x01;            // keyboard irq
        ccb |= 0x40;            // request set-1 translation when supported
        ccb &= (uint8_t)~0x10;  // first ps/2 port clock enabled

        g_set1_expected = kb_write_ccb(ccb);
    } else {
        SerialLogger::Log("Keyboard: 8042 command byte unavailable, passive polling fallback\r\n");
    }

    if (kb_wait_input_empty()) {
        kb_out(0x64, 0xAE);
    }

    kb_flush_output();

    if (kb_wait_input_empty()) {
        kb_out(0x60, 0xF4);
    }

    // consume the keyboard's 0xf4 ack so no stale byte stays in the 8042 output buffer.
    // mouse init later reads the controller config, and a leftover ack there disables the
    // keyboard clock.
    if (kb_wait_output_full()) {
        uint8_t ack = kb_in(0x60);
        g_kbdiag_init[2] = 1; g_kbdiag_init[3] = ack;   // [kbdiag]: did the ps/2 keyboard answer 0xF4
    }
    g_kbdiag_init[0] = have_ccb ? 1 : 0; g_kbdiag_init[1] = ccb;

    // skip typematic/led programming during early init.
    // some laptop ec / i8042 implementations misbehave when we send extra
    // setup commands before the controller has fully settled.
    SerialLogger::Log("Keyboard: Skipping early typematic/LED programming for compatibility\r\n");
    
    SerialLogger::Log("Keyboard: Enhanced Driver initialized\r\n");
}

// reset, defaults, leds off, scanning on, each with its answer in the log. the ps/2 mouse probe
// can leave a keyboard-only controller (laptop) in any state. runs before the input loop.
static int kb_cmd(uint8_t c) {
    for (int t = 0; t < 3; t++) {
        if (!kb_wait_input_empty()) return -1;
        kb_out(0x60, c);
        if (!kb_wait_output_full()) return -2;
        const uint8_t r = kb_in(0x60);
        if (r != 0xFE) return r;   // 0xFE = send it again
    }
    return -3;
}
void Keyboard::Restart() {
    kb_flush_output();
    int r[6];
    r[0] = kb_cmd(0xF5);                 // scanning off while we talk
    r[1] = kb_cmd(0xF6);                 // defaults
    r[2] = kb_cmd(0xED); r[3] = r[2] == 0xFA ? kb_cmd(0x00) : -9;   // leds off
    r[4] = kb_cmd(0xEE);                 // echo: answers 0xEE
    r[5] = kb_cmd(0xF4);                 // scanning on
    SerialLogger::Log("Keyboard: restart answers (off, defaults, leds, leds, echo, on):");
    for (int i = 0; i < 6; i++) { SerialLogger::Log(" "); SerialLogger::LogHex((uint32_t)r[i]); }
    SerialLogger::Log("\r\n");
}

void Keyboard::SetLEDs(bool num_lock, bool caps_lock, bool scroll_lock) {
    state.num_lock = num_lock;
    state.caps_lock = caps_lock;
    state.scroll_lock = scroll_lock;
    UpdateLEDs();
}

void Keyboard::UpdateLEDs() {
    USB::SetKeyboardLeds(state.num_lock, state.caps_lock, state.scroll_lock);
    __atomic_add_fetch(&g_kb_irq_hold, 1, __ATOMIC_ACQUIRE);
    uint8_t led_byte = 0;
    if (state.scroll_lock) led_byte |= 0x01;
    if (state.num_lock) led_byte |= 0x02;
    if (state.caps_lock) led_byte |= 0x04;
    
    int timeout = 50000;
    while ((Status() & 0x02) && timeout-- > 0) {} // wait for input buffer empty
    
    Out(0x60, 0xED); // set leds command
    
    // wait for ack
    timeout = 50000;
    bool got_ack = false;
    while (timeout-- > 0) {
        if (Status() & 0x01) {
            if (In(0x60) == 0xFA) {
                got_ack = true;
                break;
            }
        }
    }
    
    if (got_ack) {
        // send led data
        timeout = 50000;
        while ((Status() & 0x02) && timeout-- > 0) {}
        Out(0x60, led_byte);
        
        // wait for final ack
        timeout = 50000;
        while (timeout-- > 0) {
            if (Status() & 0x01) {
                if (In(0x60) == 0xFA) break;
            }
        }
        
        SerialLogger::Log("Keyboard: LEDs updated (");
        SerialLogger::LogHex(led_byte);
        SerialLogger::Log(")\r\n");
    } else {
        SerialLogger::Log("Keyboard: LED update failed\r\n");
    }
    __atomic_sub_fetch(&g_kb_irq_hold, 1, __ATOMIC_RELEASE);
}

void Keyboard::SetRepeatRate(uint8_t rate, uint8_t delay) {
    // rate: 0-31 (30 cps to 2 cps), delay: 0-3 (250ms to 1000ms)
    __atomic_add_fetch(&g_kb_irq_hold, 1, __ATOMIC_ACQUIRE);
    uint8_t data = (delay & 0x03) << 5;
    data |= rate & 0x1F;
    
    int timeout = 50000;
    while ((Status() & 0x02) && timeout-- > 0) {}
    
    Out(0x60, 0xF3); // set typematic rate/delay
    
    // wait for ack
    timeout = 50000;
    bool got_ack = false;
    while (timeout-- > 0) {
        if (Status() & 0x01) {
            if (In(0x60) == 0xFA) {
                got_ack = true;
                break;
            }
        }
    }
    
    if (got_ack) {
        timeout = 50000;
        while ((Status() & 0x02) && timeout-- > 0) {}
        Out(0x60, data);
        
        // wait for final ack
        timeout = 50000;
        while (timeout-- > 0) {
            if (Status() & 0x01) {
                if (In(0x60) == 0xFA) break;
            }
        }
        
        SerialLogger::Log("Keyboard: Repeat rate set (");
        SerialLogger::LogHex(data);
        SerialLogger::Log(")\r\n");
    }
    __atomic_sub_fetch(&g_kb_irq_hold, 1, __ATOMIC_RELEASE);
}

void Keyboard::EnableTypematic(bool enable) {
    g_typematic_enabled = enable;
    if (!enable) {
        g_repeat_key = KEY_UNKNOWN;
        g_repeat_char = 0;
    }
}

bool Keyboard::DevSelfTest() {
    KeyCallback saved_cb = callback;
    bool saved_a = keys[(int)KEY_A];
    uint8_t saved_head = head, saved_tail = tail;
    ScancodeSet saved_set = g_active_set;
    bool saved_exp = g_set1_expected;
    bool saved_e0 = e0_prefix, saved_break = set2_break_prefix;

    callback = nullptr;
    // a controller that ignores the translation bit must not claim set 1
    g_kb_test_io = true;
    g_kb_test_out_full = false;
    g_kb_test_expect_ccb = false;
    g_kb_test_ccb = 0x10;
    g_kb_test_ccb_mask = (uint8_t)~0x40;
    Init();
    bool ignored_exp = !g_set1_expected;
    g_active_set = ScancodeSet::SET1;
    e0_prefix = false;
    set2_break_prefix = false;
    keys[(int)KEY_ESC] = false;
    HandleScancode(0x76);   // set 2 make Esc (0x76 is unknown in set 1)
    bool ign_down = keys[(int)KEY_ESC];
    HandleScancode(0xF0);
    HandleScancode(0x76);
    bool ign_up = !keys[(int)KEY_ESC];
    g_kb_test_out_full = false;
    g_kb_test_expect_ccb = false;
    g_kb_test_ccb = 0x20;
    g_kb_test_ccb_mask = 0xFF;
    Init();
    bool honored_exp = g_set1_expected;
    g_kb_test_io = false;
    bool sim_ok = ignored_exp && ign_down && ign_up && honored_exp;
    SerialLogger::Log(sim_ok ? "[devself] keyboard translation readback: ok\r\n"
                             : "[devself] keyboard translation readback: FAIL\r\n");

    keys[(int)KEY_A] = false;
    g_pause_seq_remaining = 0;
    g_active_set = ScancodeSet::SET1;
    g_set1_expected = true;
    e0_prefix = false;
    set2_break_prefix = false;

    HandleScancode(0xF0);
    bool stayed_set1 = (g_active_set == ScancodeSet::SET1);
    HandleScancode(0x1E);
    bool down = keys[(int)KEY_A];
    HandleScancode(0x9E);
    bool up = !keys[(int)KEY_A];

    keys[(int)KEY_A] = saved_a;
    head = saved_head;
    tail = saved_tail;
    g_active_set = saved_set;
    g_set1_expected = saved_exp;
    e0_prefix = saved_e0;
    set2_break_prefix = saved_break;
    callback = saved_cb;
    bool ok = stayed_set1 && down && up;
    SerialLogger::Log(ok ? "[devself] keyboard set1 f0: ok\r\n"
                         : "[devself] keyboard set1 f0: FAIL\r\n");
    return ok && sim_ok;
}

void Keyboard::SelfTest() {
    SerialLogger::Log("Keyboard: Running self-test...\r\n");
    
    // controller self-test
    int timeout = 50000;
    while ((Status() & 0x02) && timeout-- > 0) {}
    Out(0x64, 0xAA);
    
    timeout = 100000;
    while (timeout-- > 0) {
        if (Status() & 0x01) {
            uint8_t result = In(0x60);
            if (result == 0x55) {
                SerialLogger::Log("Keyboard: Controller self-test PASSED\r\n");
            } else {
                SerialLogger::Log("Keyboard: Controller self-test FAILED (");
                SerialLogger::LogHex(result);
                SerialLogger::Log(")\r\n");
            }
            break;
        }
    }
    
    // interface test
    timeout = 50000;
    while ((Status() & 0x02) && timeout-- > 0) {}
    Out(0x64, 0xAB);
    
    timeout = 100000;
    while (timeout-- > 0) {
        if (Status() & 0x01) {
            uint8_t result = In(0x60);
            if (result == 0x00) {
                SerialLogger::Log("Keyboard: Interface test PASSED\r\n");
            } else {
                SerialLogger::Log("Keyboard: Interface test FAILED (");
                SerialLogger::LogHex(result);
                SerialLogger::Log(")\r\n");
            }
            break;
        }
    }
}

bool Keyboard::GetControllerStatus(uint8_t& status) {
    status = Status();
    return true;
}

void Keyboard::FlushBuffers() {
    __atomic_store_n(&head, (uint8_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(&tail, (uint8_t)0, __ATOMIC_RELEASE);
    g_repeat_key = KEY_UNKNOWN;
    g_repeat_char = 0;
    for (int i = 0; i < 1000 && (Status() & 0x01); i++) {
        In(0x60);
    }
}

void Keyboard::InitUSB() {
    for (int i = 0; i < 64; i++) {
        for (int j = 0; j < 8; j++) usb_prev_reports[i][j] = 0;
    }
    SerialLogger::Log("Keyboard: USB HID support initialized\r\n");
}

static volatile uint32_t g_usb_boards = 0; static volatile bool g_old_last = false;
bool Keyboard::OldOneInUse() { return g_old_last || !g_usb_boards; }

bool Keyboard::AddUSBDevice(uint8_t device_id) {
    g_usb_boards = g_usb_boards + 1;
    if (device_id < 64) {
        for (int i = 0; i < 8; i++) usb_prev_reports[device_id][i] = 0;
    }
    SerialLogger::Log("Keyboard: USB device ");
    SerialLogger::LogHex(device_id);
    SerialLogger::Log(" added\r\n");
    return true;
}

void Keyboard::RemoveUSBDevice(uint8_t device_id) {
    if (g_usb_boards) g_usb_boards = g_usb_boards - 1;
    if (device_id < 64) {
        uint8_t* prev = usb_prev_reports[device_id];
        static const Key mod_map[8] = {KEY_LCTRL, KEY_LSHIFT, KEY_LALT, KEY_LSUPER,
                                       KEY_RCTRL, KEY_RSHIFT, KEY_RALT, KEY_RSUPER};
        for (int i = 0; i < 8; i++) {
            if (!(prev[0] & (1u << i))) continue;
            Key key = mod_map[i];
            if (!keys[(int)key]) continue;
            keys[(int)key] = false;
            if (key == KEY_LSHIFT || key == KEY_RSHIFT) state.shift = false;
            if (key == KEY_LCTRL || key == KEY_RCTRL) state.ctrl = false;
            if (key == KEY_LALT || key == KEY_RALT) state.alt = false;
            if (key == KEY_LSUPER || key == KEY_RSUPER) state.super = false;
            if (callback) callback(key, 0, false);
        }
        for (int i = 2; i < 8; i++) {
            if (!prev[i]) continue;
            Key key = usb_hid_usage_to_key(prev[i]);
            if (key == KEY_UNKNOWN) continue;
            if (keys[(int)key]) {
                keys[(int)key] = false;
                if (callback) callback(key, 0, false);
            }
        }
        for (int i = 0; i < 8; i++) prev[i] = 0;
    }
    SerialLogger::Log("Keyboard: USB device ");
    SerialLogger::LogHex(device_id);
    SerialLogger::Log(" removed\r\n");
}

void Keyboard::ProcessUSBReport(uint8_t device_id, const uint8_t* report, size_t length) {
    HwInfo::NoteUsbKeyboard();   // bare-metal input diagnostics
    if (!report || length < 8 || device_id >= 64) return;
    for (int i = 0; i < 8; i++) if (report[i]) g_old_last = false;

    uint8_t* prev = usb_prev_reports[device_id];

    // phantom state (too many keys at once): every key slot is ErrorRollOver
    // (0x01). it says nothing about which keys are down, so keep the last
    // report; treating it as real released every held key, then pressed them
    // again on the next report (a repeated character).
    if (report[2] == 0x01) return;

    // modifier keys: bit 0=lctrl,1=lshift,2=lalt,3=lsuper,4=rctrl,5=rshift,6=ralt,7=rsuper
    Key mod_map[8] = {KEY_LCTRL, KEY_LSHIFT, KEY_LALT, KEY_LSUPER,
                      KEY_RCTRL, KEY_RSHIFT, KEY_RALT, KEY_RSUPER};
    for (int i = 0; i < 8; i++) {
        bool was_down = (prev[0] & (1u << i)) != 0;
        bool is_down = (report[0] & (1u << i)) != 0;
        if (was_down == is_down) continue;

        Key key = mod_map[i];
        keys[(int)key] = is_down;
        if (key == KEY_LSHIFT || key == KEY_RSHIFT) state.shift = is_down;
        if (key == KEY_LCTRL || key == KEY_RCTRL) state.ctrl = is_down;
        if (key == KEY_LALT || key == KEY_RALT) state.alt = is_down;
        if (key == KEY_LSUPER || key == KEY_RSUPER) state.super = is_down;

        if (callback) callback(key, is_down ? KeyToChar(key, state.shift, state.caps_lock) : 0, is_down);
    }

    // released keys
    for (int i = 2; i < 8; i++) {
        uint8_t old_usage = prev[i];
        if (old_usage == 0) continue;
        if (!usb_report_contains(report, old_usage)) {
            Key key = usb_hid_usage_to_key(old_usage);
            if (key == KEY_UNKNOWN) continue;
            keys[(int)key] = false;
            if (callback) callback(key, 0, false);
        }
    }

    // pressed keys
    for (int i = 2; i < 8; i++) {
        uint8_t new_usage = report[i];
        if (new_usage == 0) continue;
        if (!usb_report_contains(prev, new_usage)) {
            Key key = usb_hid_usage_to_key(new_usage);
            if (key == KEY_UNKNOWN) continue;

            keys[(int)key] = true;
            // the lock keys were caps-only on usb; num/scroll track + show too.
            if (key == KEY_CAPSLOCK) {
                state.caps_lock = !state.caps_lock;
                UpdateLEDs();
                Osd::ShowLock(Osd::KIND_CAPS, state.caps_lock);
            }
            if (key == KEY_NUMLOCK) {
                state.num_lock = !state.num_lock;
                UpdateLEDs();
                Osd::ShowLock(Osd::KIND_NUM, state.num_lock);
            }
            if (key == KEY_SCROLLLOCK) {
                state.scroll_lock = !state.scroll_lock;
                UpdateLEDs();
                Osd::ShowLock(Osd::KIND_SCROLL, state.scroll_lock);
            }

            char ch = KeyToChar(key, state.shift, state.caps_lock);
            if (ch) Enqueue(ch);
            if (callback) callback(key, ch, true);
        }
    }

    for (int i = 0; i < 8; i++) prev[i] = report[i];
}

// raw scancode ring between the 8042 and Poll(). the irq1 handler fills it as soon as a key arrives. a
// cooperative poll loop can stall for gaps of up to about 1 s, and the controller's own queue is too
// small to hold keys for that long. Poll() drains the ring in order. producers (the irq and Poll's own
// hardware read) are serialised by g_sc_prod_lock, and the only consumer is Poll() under g_input_lock.
static constexpr uint32_t KB_SC_RING = 512;
static volatile uint8_t  g_sc_ring[KB_SC_RING];
static volatile uint32_t g_sc_head = 0, g_sc_tail = 0;
static volatile bool     g_sc_prod_lock = false;

static inline uint8_t kb_inb(uint16_t p) { uint8_t r; __asm__ __volatile__("inb %1, %0" : "=a"(r) : "Nd"(p)); return r; }

// move keyboard bytes (not mouse bytes) from the 8042 into the ring; caller holds the
// producer lock. returns how many bytes it moved.
static uint32_t kb_hw_to_ring() {
    uint32_t n = 0;
    for (int i = 0; i < 64; i++) {
        uint8_t st = kb_inb(0x64);
        if (!(st & 0x01)) break;
        if (st & 0x20) break;   // mouse byte: Mouse::Poll owns it
        uint8_t sc = kb_inb(0x60);
        if (!(sc & 0x80)) g_old_last = true;
        uint32_t h = __atomic_load_n(&g_sc_head, __ATOMIC_RELAXED);
        uint32_t t = __atomic_load_n(&g_sc_tail, __ATOMIC_ACQUIRE);
        if (h - t >= KB_SC_RING) { __atomic_add_fetch(&g_kbdbg[0], 1, __ATOMIC_RELAXED); continue; }
        g_sc_ring[h % KB_SC_RING] = sc;
        __atomic_store_n(&g_sc_head, h + 1, __ATOMIC_RELEASE);
        n++;
    }
    return n;
}

void Keyboard::IrqHoldBegin() { __atomic_add_fetch(&g_kb_irq_hold, 1, __ATOMIC_ACQUIRE); }
void Keyboard::IrqHoldEnd()   { __atomic_sub_fetch(&g_kb_irq_hold, 1, __ATOMIC_RELEASE); }
void Keyboard::Reinit() {
    IrqHoldBegin();
    while (__atomic_test_and_set(&g_sc_prod_lock, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause");
    Init();
    __atomic_clear(&g_sc_prod_lock, __ATOMIC_RELEASE);
    IrqHoldEnd();
}

static void kb_irq1(InterruptFrame*) {
    if (__atomic_load_n(&g_kb_irq_hold, __ATOMIC_ACQUIRE)) return;
    if (__atomic_test_and_set(&g_sc_prod_lock, __ATOMIC_ACQUIRE)) return;   // Poll is mid-read and will finish the drain
    if (kb_hw_to_ring()) __atomic_add_fetch(&g_kbdbg[5], 1, __ATOMIC_RELAXED);
    __atomic_clear(&g_sc_prod_lock, __ATOMIC_RELEASE);
}

void Keyboard::Poll() {
    // arm irq-time capture only now: init-time code (mouse init reads the 8042 config byte)
    // must keep sole use of port 0x60 until the input loop is running.
    static bool s_irq_armed = false;
    if (!s_irq_armed) { s_irq_armed = true; HAL::RegisterIRQHandler(1, kb_irq1); }
    HwInfo::NotePoll();   // proves the input loop is still running
    // copy current to prev BEFORE we mutate keys[] from this drain - that way
    // IsKeyPressed() reflects the edges that landed during this exact tick.
    for(int i=0; i<256; i++) prev_keys[i] = keys[i];

    {   // gap between polls: a long gap lets the 8042/qemu queue (16 bytes) overflow
        static uint32_t s_last_poll_ms = 0;
        uint32_t nowp = (uint32_t)Timer::GetRealMs();
        // the first poll has no previous timestamp; counting from the epoch
        // printed the boot time itself as a maxgap (15900ms on the laptop).
        if (s_last_poll_ms) {
            uint32_t gap = nowp - s_last_poll_ms;
            if (gap < 100000 && gap > g_kbdbg[1]) g_kbdbg[1] = gap;
        }
        s_last_poll_ms = nowp;
    }
    // pull whatever the 8042 holds into the scancode ring (irqs off so the irq1 handler on
    // this cpu cannot interleave), then run the ring - which also holds every byte the irq1
    // handler captured while nothing was polling.
    {
        uint64_t fl; __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(fl) : : "memory");
        while (__atomic_test_and_set(&g_sc_prod_lock, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause");
        uint32_t n = kb_hw_to_ring();
        __atomic_clear(&g_sc_prod_lock, __ATOMIC_RELEASE);
        if (fl & 0x200) __asm__ __volatile__("sti" : : : "memory");
        if (n > g_kbdbg[2]) g_kbdbg[2] = n;
    }
    int loop_limit = 512;
    while (loop_limit-- > 0) {
        uint32_t t = __atomic_load_n(&g_sc_tail, __ATOMIC_RELAXED);
        if (t == __atomic_load_n(&g_sc_head, __ATOMIC_ACQUIRE)) break;
        uint8_t sc = g_sc_ring[t % KB_SC_RING];
        __atomic_store_n(&g_sc_tail, t + 1, __ATOMIC_RELEASE);
        HandleScancode(sc);
    }

    if (g_typematic_enabled && g_repeat_key != KEY_UNKNOWN) {
        uint32_t now = (uint32_t)Timer::GetRealMs();
        // check that the key is still down. if the release scancode was missed (usb to ps/2
        // translators sometimes drop one), stop repeating so that a stuck "phantom" key does not
        // keep typing.
        if (!keys[(int)g_repeat_key]) {
            g_repeat_key = KEY_UNKNOWN;
            g_repeat_char = 0;
        } else if ((int32_t)(now - g_repeat_next_ms) >= 0 &&
                   (int32_t)(now - g_repeat_start_ms) >= (int32_t)TYPEMATIC_DELAY_MS) {
            if (g_repeat_char) Enqueue(g_repeat_char);
            if (callback) callback(g_repeat_key, g_repeat_char, true);
            // Schedule next tick; if we overshot many periods (e.g. paused),
            // re-anchor to "now" rather than spamming the queue.
            uint32_t step = TYPEMATIC_PERIOD_MS;
            uint32_t next = g_repeat_next_ms + step;
            if ((int32_t)(now - next) > (int32_t)step) next = now + step;
            g_repeat_next_ms = next;
        }
    }
}

// SPSC ring: producer is HandleScancode (always called from Poll on the
// consumer thread today, but the indices are also touched by GetChar from
// other code paths). Treat head/tail as atomic to be future-proof and to
// give the compiler the right barriers.
bool Keyboard::HasChar() {
    uint8_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    uint8_t t = __atomic_load_n(&tail, __ATOMIC_RELAXED);
    return h != t;
}
char Keyboard::GetChar() {
    uint8_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    uint8_t t = __atomic_load_n(&tail, __ATOMIC_RELAXED);
    if (h == t) return 0;
    char c = buf[t];
    g_char_bits = g_buf_mods[t];
    __atomic_store_n(&tail, (uint8_t)(t + 1), __ATOMIC_RELEASE);
    return c;
}
bool Keyboard::IsKeyDown(Key key) { return keys[(int)key]; }
bool Keyboard::IsKeyPressed(Key key) { return keys[(int)key] && !prev_keys[(int)key]; }
const KeyboardState& Keyboard::GetState() { return state; }
void Keyboard::SetMomentOn(bool on) { g_moment_on = on; }
uint8_t Keyboard::ModBits() {
    return (uint8_t)((state.shift ? 1 : 0) | (state.ctrl ? 2 : 0) | (state.alt ? 4 : 0) | (state.super ? 8 : 0) |
                     (state.caps_lock ? 16 : 0) | (state.num_lock ? 32 : 0) | (state.scroll_lock ? 64 : 0));
}
static KeyboardState of_bits(KeyboardState s, int b) {
    s.shift = b & 1; s.ctrl = b & 2; s.alt = b & 4; s.super = b & 8;
    s.caps_lock = b & 16; s.num_lock = b & 32; s.scroll_lock = b & 64;
    return s;
}
void Keyboard::SetMomentBits(int bits) { __atomic_store_n(&g_moment_bits, bits, __ATOMIC_RELEASE); }
KeyboardState Keyboard::Moment() {
    const int b = __atomic_load_n(&g_moment_bits, __ATOMIC_ACQUIRE);
    return g_moment_on && b >= 0 ? of_bits(state, b) : state;
}
KeyboardState Keyboard::CharState() { return g_moment_on ? of_bits(state, g_char_bits) : state; }
void Keyboard::SetCallback(KeyCallback cb) { callback = cb; }

uint8_t Keyboard::Status() { return In(0x64); }
uint8_t Keyboard::In(uint16_t p) { uint8_t r; __asm__ __volatile__("inb %1, %0" : "=a"(r) : "Nd"(p)); return r; }
void Keyboard::Out(uint16_t p, uint8_t v) { __asm__ __volatile__("outb %0, %1" : : "a"(v), "Nd"(p)); }
volatile uint64_t g_kbd_typed_ms = 0;   // the last typed character: a touchpad tap right after it is a palm (kld_input.cpp)
volatile uint32_t g_kbd_typed_run = 0;  // characters in quick succession, for the longer palm timeout (kld_touch.cpp)

void Keyboard::Enqueue(char c) {
    // shortcuts are not typing: with ctrl, alt or super held the pad stays on
    if (!state.ctrl && !state.alt && !state.super) {
        const uint64_t now = Scheduler::NowMs();
        g_kbd_typed_run = (g_kbd_typed_ms && now - g_kbd_typed_ms < 500) ? g_kbd_typed_run + 1 : 1;
        g_kbd_typed_ms = now;
    }
    if (!c) return;
    // the blue error screen owns the keyboard while it is up.
    if (ErrorScreen::Active()) { ErrorScreen::OnChar(c); return; }
    uint8_t h = __atomic_load_n(&head, __ATOMIC_RELAXED);
    uint8_t t = __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
    uint8_t next = (uint8_t)(h + 1);
    // Drop on overflow rather than overwriting unread data.
    if (next == t) { __atomic_add_fetch(&g_kbdbg[0], 1, __ATOMIC_RELAXED); return; }
    __atomic_add_fetch(&g_kbdbg[3], 1, __ATOMIC_RELAXED);
    buf[h] = c;
    g_buf_mods[h] = ModBits();
    __atomic_store_n(&head, next, __ATOMIC_RELEASE);
}

static Key ScancodeSet2ToKey(uint8_t sc, bool e0) {
    if (!e0) {
        switch (sc) {
            case 0x76: return KEY_ESC;
            case 0x16: return KEY_1; case 0x1E: return KEY_2; case 0x26: return KEY_3; case 0x25: return KEY_4;
            case 0x2E: return KEY_5; case 0x36: return KEY_6; case 0x3D: return KEY_7; case 0x3E: return KEY_8;
            case 0x46: return KEY_9; case 0x45: return KEY_0; case 0x4E: return KEY_MINUS; case 0x55: return KEY_EQUAL;
            case 0x66: return KEY_BACKSPACE;
            case 0x0D: return KEY_TAB;
            case 0x15: return KEY_Q; case 0x1D: return KEY_W; case 0x24: return KEY_E; case 0x2D: return KEY_R;
            case 0x2C: return KEY_T; case 0x35: return KEY_Y; case 0x3C: return KEY_U; case 0x43: return KEY_I;
            case 0x44: return KEY_O; case 0x4D: return KEY_P; case 0x54: return KEY_LBRACKET; case 0x5B: return KEY_RBRACKET;
            case 0x5A: return KEY_ENTER;
            case 0x14: return KEY_LCTRL;
            case 0x1C: return KEY_A; case 0x1B: return KEY_S; case 0x23: return KEY_D; case 0x2B: return KEY_F;
            case 0x34: return KEY_G; case 0x33: return KEY_H; case 0x3B: return KEY_J; case 0x42: return KEY_K;
            case 0x4B: return KEY_L; case 0x4C: return KEY_SEMICOLON; case 0x52: return KEY_QUOTE; case 0x0E: return KEY_GRAVE;
            case 0x12: return KEY_LSHIFT;
            case 0x5D: return KEY_BACKSLASH;
            case 0x1A: return KEY_Z; case 0x22: return KEY_X; case 0x21: return KEY_C; case 0x2A: return KEY_V;
            case 0x32: return KEY_B; case 0x31: return KEY_N; case 0x3A: return KEY_M; case 0x41: return KEY_COMMA;
            case 0x49: return KEY_PERIOD; case 0x4A: return KEY_SLASH;
            case 0x59: return KEY_RSHIFT;
            case 0x11: return KEY_LALT;
            case 0x29: return KEY_SPACE;
            case 0x58: return KEY_CAPSLOCK;
            case 0x05: return KEY_F1; case 0x06: return KEY_F2; case 0x04: return KEY_F3; case 0x0C: return KEY_F4;
            case 0x03: return KEY_F5; case 0x0B: return KEY_F6; case 0x83: return KEY_F7; case 0x0A: return KEY_F8;
            case 0x01: return KEY_F9; case 0x09: return KEY_F10; case 0x78: return KEY_F11; case 0x07: return KEY_F12;
            case 0x77: return KEY_NUMLOCK;
            case 0x7E: return KEY_SCROLLLOCK;
            case 0x6C: return KEY_KP_7; case 0x75: return KEY_KP_8; case 0x7D: return KEY_KP_9; case 0x7B: return KEY_KP_SUBTRACT;
            case 0x6B: return KEY_KP_4; case 0x73: return KEY_KP_5; case 0x74: return KEY_KP_6; case 0x79: return KEY_KP_ADD;
            case 0x69: return KEY_KP_1; case 0x72: return KEY_KP_2; case 0x7A: return KEY_KP_3; case 0x70: return KEY_KP_0;
            case 0x71: return KEY_KP_DECIMAL;
            default: return KEY_UNKNOWN;
        }
    }

    switch (sc) {
        case 0x14: return KEY_RCTRL;
        case 0x11: return KEY_RALT;
        case 0x4A: return KEY_KP_DIVIDE;
        case 0x5A: return KEY_KP_ENTER;
        case 0x6B: return KEY_LEFT;
        case 0x72: return KEY_DOWN;
        case 0x74: return KEY_RIGHT;
        case 0x75: return KEY_UP;
        case 0x69: return KEY_END;
        case 0x6C: return KEY_HOME;
        case 0x70: return KEY_INSERT;
        case 0x71: return KEY_DELETE;
        case 0x7A: return KEY_PAGEDOWN;
        case 0x7D: return KEY_PAGEUP;
        case 0x1F: return KEY_LSUPER;
        case 0x27: return KEY_RSUPER;
        case 0x2F: return KEY_MENU;
        // set 2 multimedia (e0 prefix): mute, volume down/up, play/pause.
        case 0x23: return KEY_MUTE;
        case 0x21: return KEY_VOLUMEDOWN;
        case 0x32: return KEY_VOLUMEUP;
        case 0x34: return KEY_PLAYPAUSE;
        default: return KEY_UNKNOWN;
    }
}

void Keyboard::HandleScancode(uint8_t sc) {
    HwInfo::NoteScancode(sc);   // bare-metal input diagnostics
    // Drain the Pause/Break multi-byte sequence (E1 1D 45 E1 9D C5). We
    // already counted the E1 below; just swallow the remainder.
    if (g_pause_seq_remaining > 0) {
        g_pause_seq_remaining--;
        if (g_pause_seq_remaining == 0) {
            // Emit a synthetic press+release for KEY_PAUSE so the focused app
            // sees an edge instead of silently dropping every Pause.
            Key key = KEY_PAUSE;
            keys[(int)key] = true;
            if (callback) callback(key, 0, true);
            keys[(int)key] = false;
            if (callback) callback(key, 0, false);
        }
        return;
    }

    // Single-byte controller responses - swallow without touching state.
    // in set 1, 0xaa is also the left-shift release: only treat it as bat-ok
    // when shift isn't held (and not after e0), else shift sticks.
    bool bat_ok = sc == KB_RESP_BAT_OK &&
                  (g_active_set == ScancodeSet::SET2 ||
                   (!keys[(int)KEY_LSHIFT] && !e0_prefix));
    if (sc == KB_RESP_ACK || sc == KB_RESP_NAK || bat_ok ||
        sc == KB_RESP_BAT_FAIL || sc == KB_RESP_ECHO) {
        return;
    }

    if (sc == KB_PREFIX_PAUSE) {
        g_pause_seq_remaining = 5;
        return;
    }
    if (sc == 0xE0) {
        e0_prefix = true;
        return;
    }
    if (sc == 0xF0 && !(g_set1_expected && g_active_set == ScancodeSet::SET1)) {
        // Only set 2 emits raw F0 as a break prefix. In set 1 with translation
        // programmed, F0 is the release of key 0x70 (Japanese Kana) and must
        // not latch set 2.
        g_active_set = ScancodeSet::SET2;
        set2_break_prefix = true;
        return;
    }

    bool release;
    uint8_t code;
    Key key;
    if (g_active_set == ScancodeSet::SET2) {
        // In set 2 the make/break distinction comes from the F0 prefix, not
        // the high bit. F7 = 0x83 with no F0 means PRESS of F7, not release.
        release = set2_break_prefix;
        code = sc;
        key = ScancodeSet2ToKey(code, e0_prefix);
    } else {
        release = (sc & 0x80) != 0;
        code = (uint8_t)(sc & 0x7F);
        key = ScancodeToKey(code, e0_prefix);
        if (key == KEY_UNKNOWN && !g_set1_expected) {
            // Sticky fallback: some BIOSes pass set 2 through despite our
            // translation flag - try the alternate table.
            Key alt = ScancodeSet2ToKey(sc, e0_prefix);
            if (alt != KEY_UNKNOWN) {
                // Set 2 has no high-bit break; demote and let set 2 path own it.
                key = alt;
                release = false;
            }
        }
    }
    e0_prefix = false;
    set2_break_prefix = false;

    if (key == KEY_UNKNOWN) return;
    int kidx = (int)key;
    if (kidx < 0 || kidx >= 256) return;

    bool is_mod = (key == KEY_LSHIFT || key == KEY_RSHIFT ||
                   key == KEY_LCTRL  || key == KEY_RCTRL  ||
                   key == KEY_LALT   || key == KEY_RALT   ||
                   key == KEY_LSUPER || key == KEY_RSUPER);

    uint32_t now = (uint32_t)Timer::GetRealMs();

    // accessibility filters (BEFORE state mutation so a swallowed press
    // does not poison modifier state).
    if (!release) {
        if (g_bounce_keys_ms > 0 && !is_mod) {
            uint32_t last = g_last_press_ms[kidx];
            if (last != 0 && (now - last) < g_bounce_keys_ms) {
                return;
            }
        }
        // Suppress hardware auto-repeat when the same key is reported pressed
        // without an intervening release. We do our own typematic in software.
        if (keys[kidx]) {
            return;
        }
        g_press_start_ms[kidx] = now;
    } else {
        if (g_slow_keys_ms > 0 && !is_mod && keys[kidx]) {
            uint32_t held = now - g_press_start_ms[kidx];
            if (held < g_slow_keys_ms) {
                keys[kidx] = false;
                // Cancel any pending repeat for this key.
                if (g_repeat_key == key) {
                    g_repeat_key = KEY_UNKNOWN;
                    g_repeat_char = 0;
                }
                return;
            }
        }
    }

    keys[kidx] = !release;

    // sticky modifier latches
    if (g_sticky_enabled && is_mod && !release) {
        // Toggle latch on each fresh modifier press; the actual modifier
        // state stays as reported by the hardware so chording also works.
        if (key == KEY_LSHIFT || key == KEY_RSHIFT) g_latch_shift = !g_latch_shift;
        if (key == KEY_LCTRL  || key == KEY_RCTRL ) g_latch_ctrl  = !g_latch_ctrl;
        if (key == KEY_LALT   || key == KEY_RALT  ) g_latch_alt   = !g_latch_alt;
        if (key == KEY_LSUPER || key == KEY_RSUPER) g_latch_super = !g_latch_super;
        Audio::Beep(g_latch_shift||g_latch_ctrl||g_latch_alt||g_latch_super ? 1200 : 600, 30);
        // Still update modifier state so the chord works while the user
        // physically holds the key.
    }

    // Track hardware-real modifier state. Released hardware modifiers may
    // remain latched-on via stickys; we apply that below.
    bool hw_shift = keys[(int)KEY_LSHIFT] || keys[(int)KEY_RSHIFT];
    bool hw_ctrl  = keys[(int)KEY_LCTRL]  || keys[(int)KEY_RCTRL];
    bool hw_alt   = keys[(int)KEY_LALT]   || keys[(int)KEY_RALT];
    bool hw_super = keys[(int)KEY_LSUPER] || keys[(int)KEY_RSUPER];

    state.shift = hw_shift || (g_sticky_enabled && g_latch_shift);
    state.ctrl  = hw_ctrl  || (g_sticky_enabled && g_latch_ctrl);
    state.alt   = hw_alt   || (g_sticky_enabled && g_latch_alt);
    state.super = hw_super || (g_sticky_enabled && g_latch_super);

    if (!release) {
        if (key == KEY_CAPSLOCK)   { state.caps_lock   = !state.caps_lock;
                                     Osd::ShowLock(Osd::KIND_CAPS, state.caps_lock); }
        if (key == KEY_NUMLOCK)    { state.num_lock    = !state.num_lock;
                                     Osd::ShowLock(Osd::KIND_NUM, state.num_lock); }
        if (key == KEY_SCROLLLOCK) { state.scroll_lock = !state.scroll_lock;
                                     Osd::ShowLock(Osd::KIND_SCROLL, state.scroll_lock); }

        // ctrl+alt+f1 to f7 switch the virtual console. the press is swallowed so that the
        // focused window does not get it too.
        if (state.ctrl && state.alt && key >= KEY_F1 && key <= KEY_F7) {
            int idx = (int)key - (int)KEY_F1;
            VConsole::Switch(idx);
            if (callback) callback(key, 0, true);
            return;
        }

        char c = KeyToChar(key, state.shift, state.caps_lock);
        if (c) Enqueue(c);
        if (callback) callback(key, c, true);

        g_last_press_ms[kidx] = now;

        // Sticky one-shot consume: after a non-modifier press, drop latches.
        if (g_sticky_enabled && !is_mod) {
            g_latch_shift = g_latch_ctrl = g_latch_alt = g_latch_super = false;
        }

        // Arm software typematic for the most recently pressed key (modifiers
        // never auto-repeat).
        if (g_typematic_enabled && !is_mod) {
            g_repeat_key = key;
            g_repeat_char = c;
            g_repeat_start_ms = now;
            g_repeat_next_ms = now + TYPEMATIC_DELAY_MS;
        }
    } else {
        if (callback) callback(key, 0, false);
        if (g_repeat_key == key) {
            g_repeat_key = KEY_UNKNOWN;
            g_repeat_char = 0;
        }
    }
}

Key Keyboard::ScancodeToKey(uint8_t sc, bool e0) {
    if (!e0) {
        switch (sc) {
            case 0x01: return KEY_ESC;
            case 0x02: return KEY_1; case 0x03: return KEY_2; case 0x04: return KEY_3; case 0x05: return KEY_4;
            case 0x06: return KEY_5; case 0x07: return KEY_6; case 0x08: return KEY_7; case 0x09: return KEY_8;
            case 0x0A: return KEY_9; case 0x0B: return KEY_0; case 0x0C: return KEY_MINUS; case 0x0D: return KEY_EQUAL;
            case 0x0E: return KEY_BACKSPACE;
            case 0x0F: return KEY_TAB;
            case 0x10: return KEY_Q; case 0x11: return KEY_W; case 0x12: return KEY_E; case 0x13: return KEY_R;
            case 0x14: return KEY_T; case 0x15: return KEY_Y; case 0x16: return KEY_U; case 0x17: return KEY_I;
            case 0x18: return KEY_O; case 0x19: return KEY_P; case 0x1A: return KEY_LBRACKET; case 0x1B: return KEY_RBRACKET;
            case 0x1C: return KEY_ENTER;
            case 0x1D: return KEY_LCTRL;
            case 0x1E: return KEY_A; case 0x1F: return KEY_S; case 0x20: return KEY_D; case 0x21: return KEY_F;
            case 0x22: return KEY_G; case 0x23: return KEY_H; case 0x24: return KEY_J; case 0x25: return KEY_K;
            case 0x26: return KEY_L; case 0x27: return KEY_SEMICOLON; case 0x28: return KEY_QUOTE; case 0x29: return KEY_GRAVE;
            case 0x2A: return KEY_LSHIFT;
            case 0x2B: return KEY_BACKSLASH;
            case 0x2C: return KEY_Z; case 0x2D: return KEY_X; case 0x2E: return KEY_C; case 0x2F: return KEY_V;
            case 0x30: return KEY_B; case 0x31: return KEY_N; case 0x32: return KEY_M; case 0x33: return KEY_COMMA;
            case 0x34: return KEY_PERIOD; case 0x35: return KEY_SLASH;
            case 0x36: return KEY_RSHIFT;
            case 0x37: return KEY_KP_MULTIPLY;
            case 0x38: return KEY_LALT;
            case 0x39: return KEY_SPACE;
            case 0x3A: return KEY_CAPSLOCK;
            case 0x3B: return KEY_F1; case 0x3C: return KEY_F2; case 0x3D: return KEY_F3; case 0x3E: return KEY_F4;
            case 0x3F: return KEY_F5; case 0x40: return KEY_F6; case 0x41: return KEY_F7; case 0x42: return KEY_F8;
            case 0x43: return KEY_F9; case 0x44: return KEY_F10;
            case 0x45: return KEY_NUMLOCK;
            case 0x46: return KEY_SCROLLLOCK;
            case 0x47: return KEY_KP_7; case 0x48: return KEY_KP_8; case 0x49: return KEY_KP_9; case 0x4A: return KEY_KP_SUBTRACT;
            case 0x4B: return KEY_KP_4; case 0x4C: return KEY_KP_5; case 0x4D: return KEY_KP_6; case 0x4E: return KEY_KP_ADD;
            case 0x4F: return KEY_KP_1; case 0x50: return KEY_KP_2; case 0x51: return KEY_KP_3; case 0x52: return KEY_KP_0;
            case 0x53: return KEY_KP_DECIMAL;
            case 0x57: return KEY_F11; case 0x58: return KEY_F12;
            default: return KEY_UNKNOWN;
        }
    } else {
        switch (sc) {
            case 0x1C: return KEY_KP_ENTER;
            case 0x1D: return KEY_RCTRL;
            case 0x35: return KEY_KP_DIVIDE;
            case 0x37: return KEY_PRINTSCREEN;
            case 0x38: return KEY_RALT;
            case 0x47: return KEY_HOME;
            case 0x48: return KEY_UP;
            case 0x49: return KEY_PAGEUP;
            case 0x4B: return KEY_LEFT;
            case 0x4D: return KEY_RIGHT;
            case 0x4F: return KEY_END;
            case 0x50: return KEY_DOWN;
            case 0x51: return KEY_PAGEDOWN;
            case 0x52: return KEY_INSERT;
            case 0x53: return KEY_DELETE;
            case 0x5B: return KEY_LSUPER;
            case 0x5C: return KEY_RSUPER;
            case 0x5D: return KEY_MENU;
            // set 1 multimedia: what most laptop fn keys send through the 8042.
            case 0x20: return KEY_MUTE;
            case 0x2E: return KEY_VOLUMEDOWN;
            case 0x30: return KEY_VOLUMEUP;
            case 0x22: return KEY_PLAYPAUSE;
            default: return KEY_UNKNOWN;
        }
    }
}

char Keyboard::KeyToChar(Key key, bool shift, bool caps) {
    // apply the inputmanager layout mapping. inputmanager::mapkey calls keyboard::keytochar,
    // so calling mapkey from here would recurse. the swap is duplicated instead, or a
    // rawkeytochar is exposed.
    
    // better: keyboard::keytochar implements the layout logic directly by querying inputmanager for current layout type.
    
    // the layout chosen in settings (kbd.layout) maps the main key block first.
    {
        int lc = KeyLayouts::MapChar((int)key, shift, caps, IsKeyDown(KEY_RALT));
        if (lc >= 0) return (char)lc;
    }

    Key mapped_key = key;
    KeyLayout layout = InputManager::GetLayout();
    
    if (layout == KeyLayout::QWERTZ_DE) {
        if (key == KEY_Y) mapped_key = KEY_Z;
        else if (key == KEY_Z) mapped_key = KEY_Y;
        // the german layout does not map symbol keys yet.
    }
    else if (layout == KeyLayout::AZERTY_FR) {
        if (key == KEY_Q) mapped_key = KEY_A;
        else if (key == KEY_A) mapped_key = KEY_Q;
        else if (key == KEY_W) mapped_key = KEY_Z;
        else if (key == KEY_Z) mapped_key = KEY_W;
        else if (key == KEY_M) mapped_key = KEY_SEMICOLON;
        else if (key == KEY_SEMICOLON) mapped_key = KEY_M;
        // add more fr specific mappings
    }
    
    // proceed with mapped_key
    key = mapped_key;

    if (key >= KEY_A && key <= KEY_Z) {
        bool upper = caps ^ shift;
        return upper ? ('A' + (key - KEY_A)) : ('a' + (key - KEY_A));
    }
    
    if (key >= KEY_0 && key <= KEY_9) {
        if (!shift) return '0' + (key - KEY_0);
        const char* syms = ")!@#$%^&*(";
        return syms[key - KEY_0];
    }
    
    if (key >= KEY_KP_0 && key <= KEY_KP_9) {
        // numlock is not handled yet.
        return '0' + (key - KEY_KP_0);
    }
    
    switch (key) {
        case KEY_SPACE: return ' ';
        case KEY_ENTER: return '\n';
        case KEY_BACKSPACE: return '\b';
        case KEY_TAB: return '\t';
        case KEY_MINUS: return shift ? '_' : '-';
        case KEY_EQUAL: return shift ? '+' : '=';
        case KEY_LBRACKET: return shift ? '{' : '[';
        case KEY_RBRACKET: return shift ? '}' : ']';
        case KEY_BACKSLASH: return shift ? '|' : '\\';
        case KEY_SEMICOLON: return shift ? ':' : ';';
        case KEY_QUOTE: return shift ? '"' : '\'';
        case KEY_GRAVE: return shift ? '~' : '`';
        case KEY_COMMA: return shift ? '<' : ',';
        case KEY_PERIOD: return shift ? '>' : '.';
        case KEY_SLASH: return shift ? '?' : '/';
        case KEY_KP_DIVIDE: return '/';
        case KEY_KP_MULTIPLY: return '*';
        case KEY_KP_SUBTRACT: return '-';
        case KEY_KP_ADD: return '+';
        case KEY_KP_DECIMAL: return '.';
        default: return 0;
    }
}
