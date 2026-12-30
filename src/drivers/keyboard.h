#pragma once
#include "../kernel/types.h"

// key codes the driver and the input layer use.
enum Key {
    KEY_UNKNOWN = 0,
    
    // alphanumeric
    KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J,
    KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T,
    KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9,
    
    // function keys
    KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, 
    KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    
    // modifiers
    KEY_LCTRL, KEY_LSHIFT, KEY_LALT, KEY_LSUPER,
    KEY_RCTRL, KEY_RSHIFT, KEY_RALT, KEY_RSUPER,
    
    // control keys
    KEY_ESC, KEY_ENTER, KEY_BACKSPACE, KEY_TAB, KEY_SPACE,
    KEY_CAPSLOCK, KEY_NUMLOCK, KEY_SCROLLLOCK,
    KEY_INSERT, KEY_DELETE, KEY_HOME, KEY_END, KEY_PAGEUP, KEY_PAGEDOWN,
    KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
    
    // punctuation
    KEY_MINUS, KEY_EQUAL, KEY_LBRACKET, KEY_RBRACKET, KEY_BACKSLASH,
    KEY_SEMICOLON, KEY_QUOTE, KEY_GRAVE, KEY_COMMA, KEY_PERIOD, KEY_SLASH,
    
    // keypad
    KEY_KP_0, KEY_KP_1, KEY_KP_2, KEY_KP_3, KEY_KP_4, 
    KEY_KP_5, KEY_KP_6, KEY_KP_7, KEY_KP_8, KEY_KP_9,
    KEY_KP_DECIMAL, KEY_KP_DIVIDE, KEY_KP_MULTIPLY, KEY_KP_SUBTRACT, KEY_KP_ADD, KEY_KP_ENTER,
    
    // media/power
    KEY_PRINTSCREEN, KEY_PAUSE, KEY_MENU, KEY_POWER, KEY_SLEEP, KEY_WAKE,

    // laptop / multimedia keys: system keys handled by InputManager, never
    // forwarded to apps. kept after KEY_WAKE so every table sized by it stays.
    KEY_MUTE, KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_PLAYPAUSE,
    KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP, KEY_WLAN
};

struct KeyboardState {
    bool shift;
    bool ctrl;
    bool alt;
    bool super;
    bool caps_lock;
    bool num_lock;
    bool scroll_lock;
    uint8_t key_bitmap[32]; // 256 bits for key states
};

enum class ScancodeSet : uint8_t {
    SET1 = 1,
    SET2 = 2,
};

class Keyboard {
public:
    static void Init();
    static void Restart();
    static void Reinit();   // after sleep, while everything runs: nobody else reads the controller meanwhile
    static void IrqHoldBegin();   // keep irq1 off the 8042 during a controller sequence
    static void IrqHoldEnd();
    static void Poll();
    static bool HasChar();
    static char GetChar();
    
    // advanced api
    static bool IsKeyDown(Key key);
    static bool IsKeyPressed(Key key); // true only on the frame it was pressed
    static const KeyboardState& GetState();
    // a key is routed some time after it went down, and by then caps lock or
    // shift may have changed again ("a, caps lock, bc" gave "ABC" under load).
    // every queued key and character carries the modifiers and locks of its own
    // moment. kurono.kbd.moment=0: the live state is read, as before
    static uint8_t ModBits();                  // the state now, packed
    static void SetMomentBits(int bits);       // the router: the key being routed, -1 none
    static KeyboardState Moment();             // of the key being routed, else now
    static KeyboardState CharState();          // of the character GetChar() gave last
    static void SetMomentOn(bool on);
    static char KeyToChar(Key key, bool shift, bool caps);
    
    // key event callback
    typedef void (*KeyCallback)(Key key, char c, bool pressed);
    static void SetCallback(KeyCallback cb);
    static KeyCallback GetCallback() { return callback; }   // to put it back
    
    // enhanced features
    static void SetLEDs(bool num_lock, bool caps_lock, bool scroll_lock);
    static void UpdateLEDs();
    static void SetRepeatRate(uint8_t rate, uint8_t delay); // rate: 0-31, delay: 0-3
    static void EnableTypematic(bool enable);
    
    static void InitUSB();
    static bool OldOneInUse();      // the last key came over the old controller, or there is no usb keyboard
    static bool AddUSBDevice(uint8_t device_id);
    static void RemoveUSBDevice(uint8_t device_id);
    static void ProcessUSBReport(uint8_t device_id, const uint8_t* report, size_t length);
    
    // diagnostics
    static void SelfTest();
    static bool DevSelfTest();   // input-path checks run by kurono.devself=1
    static bool GetControllerStatus(uint8_t& status);
    static void FlushBuffers();

    // accessibility
    static void SetStickyKeys(bool enabled);
    static void SetSlowKeys(uint32_t hold_ms);   // 0 = disabled
    static void SetBounceKeys(uint32_t bounce_ms); // 0 = disabled
    static void SetScreenReader(bool enabled);
    static bool GetScreenReader();
    static void Announce(const char* msg);  // beeps + log; routed by callers

private:
    static uint8_t Status();
    static uint8_t In(uint16_t p);
    static void Out(uint16_t p, uint8_t v);
    static void Enqueue(char c);
    static void HandleScancode(uint8_t sc);
    
    static Key ScancodeToKey(uint8_t sc, bool e0);
    
    // state
    static KeyboardState state;
    static bool e0_prefix;
    static uint8_t head;
    static uint8_t tail;
    static char buf[256];
    static KeyCallback callback;
    
    // key state tracking
    static bool keys[256]; // one flag per key, indexed by the key enum.
    static bool prev_keys[256];
};
