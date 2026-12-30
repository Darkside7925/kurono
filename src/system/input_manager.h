#pragma once
#include "../kernel/types.h"
#include "../drivers/keyboard.h"

// input manager to handle multiple devices and layouts
// supports abstraction for usb, ps/2, bluetooth keyboards

enum class DeviceType {
    PS2,
    USB,
    Bluetooth,
    Virtual
};

enum class KeyLayout {
    QWERTY_US,
    QWERTZ_DE,
    AZERTY_FR
};

struct KeyboardDevice {
    char name[64];
    DeviceType type;
    bool connected;
    int id;
};

// Stable subscriber id so a callback removed during dispatch cannot crash a
// peer.  Zero means "unassigned".
typedef uint32_t SubscriberId;

class InputManager {
public:
    static void Init();
    static void Poll();

    // device management
    static int RegisterDevice(const char* name, DeviceType type);
    static void UnregisterDevice(int id);
    static void SetDeviceStatus(int id, bool connected);
    static int GetDeviceCount();
    static KeyboardDevice* GetDevice(int index);

    // layout management
    static void SetLayout(KeyLayout layout);
    static KeyLayout GetLayout();
    static const char* GetLayoutName();

    // input processing (called by drivers)
    static void OnKeyDown(int device_id, Key key);
    static void OnKeyUp(int device_id, Key key);

    // drop every queued key edge without routing it. a modal that owns the
    // keyboard (the ksa prompt) uses this so the Enter that approved it cannot
    // replay into the app behind once the modal closes.
    static void SetTestHold(uint32_t ms);   // kurono.kbd.hold=N (test)
    static void DiscardPendingKeys();
    static uint32_t EscPresses();   // esc presses since boot
    static uint32_t NavPresses(int dir);   // left,right,up,down presses since boot

    // key edges waiting in the ring (self-test / diagnostics).
    static int PendingKeyCount();

    // queue one synthetic key edge (self-test only: the ksa suite proves that
    // DiscardPendingKeys removes exactly what the driver would have queued).
    static bool QueueTestKey(Key key, bool pressed);

    // super+/ asked for the shortcuts page: set on the input edge, taken on the
    // desktop frame so the window is made from the gui thread.
    static bool TakeOpenShortcutsRequest();

    // super+space asked for the search panel: set on the input edge, taken on
    // the desktop frame so the panel is opened from the gui thread.
    static bool TakeSearchRequest();

    // alt+f4: close the focused window, taken on the desktop frame.
    static bool TakeCloseWindowRequest();

    // focus / subscriber routing. Subscribers receive routed key events.
    // Returning SubscriberId 0 means registration failed.
    typedef void (*KeyEventCallback)(void* ctx, int device_id, Key key, bool pressed);
    static SubscriberId Subscribe(KeyEventCallback cb, void* ctx);
    static void Unsubscribe(SubscriberId id);
    static void SetFocus(SubscriberId id);
    static SubscriberId GetFocus();

    // visualizer hook
    static Key last_key;
    static bool last_key_pressed;
    static int last_device_id;

private:
    static KeyboardDevice devices[8];
    static int device_count;
    static KeyLayout current_layout;

    static char MapKey(Key key);
};
