#pragma once
#include "../kernel/types.h"

class Mouse {
public:
    static void Init();
    static void SetNoPs2(bool on);
    static void Poll();
    static bool LeftClicked();
    static bool RightClicked();
    static bool IsLeftDown();
    static bool IsOperational();
    static void ForceRedraw();
    enum DeviceType { DevUnknown=0, DevMouse=1, DevTouchpad=2 };
    // type 3 = wheel: dz is in notches, positive = wheel UP (usb hid sign) for every device
    struct Event { uint8_t type; int x; int y; int dx; int dy; int dz; uint8_t button; uint8_t buttons; uint8_t fingers; uint8_t pressure; uint8_t width; uint8_t gesture; uint64_t time_us; uint32_t ms; };
    // every left press is queued with where and when the driver saw it. a single "was clicked" flag made one
    // click out of two that fell into one slow frame, so a good double click selected an icon and did no more.
    // LeftClicked() hands them out one at a time; ClickAt and PressMs speak of the one last handed out.
    static void NotePress(int x, int y);
    static bool ClickAt(int& x, int& y);
    static uint32_t PressMs();
    static void DropClicks();
    static bool HasEvent();
    // an unconsumed press/release edge not visible in the event ring
    // (the synthetic gfx-bench button keeps its click here).
    static bool HasButtonEdge();
    static Event GetEvent();
    // two fingers on a touchpad: 1/120 of a wheel notch, positive = up. summed until the gui loop takes it, so
    // steps that share a frame add up and none is lost. ended = the fingers lifted.
    static void FingerScroll(int v120, bool ended);
    static bool HasFinger();
    static int  TakeFinger(bool* ended);
    static void PushWheel(int notches);
    static void Show();
    static void Hide();
    static void SetSpeed(uint16_t mul);
    static void SetInvertScroll(bool inv);
    static void GetPosition(int& x, int& y);
    static void DrawAt(int x, int y);
    // draw the arrow into an explicit 32bpp picture (the magnifier present's
    // final buffer) with no damage bookkeeping; a hardware cursor plane wins.
    static void SetCursorColors(uint32_t line, uint32_t fill);   // a theme's arrow
    static void DrawAtDirect(uint8_t* dst, uint32_t pitch, int x, int y);
    // software cursor footprint damage: the damage-gated compositor must repaint
    // what the arrow uncovered before the new position is drawn. the hardware
    // cursor path never needs this.
    static void DamageCursor(int x, int y);
    // where to draw the pointer at now_ns for frames of frame_ns, between the
    // reports of a slow pointer (ui/pointer_smooth.h). true = not at the newest
    // report yet, draw another frame. kurono.pointer.smooth=0: mx, my.
    static bool DrawPos(uint64_t now_ns, uint64_t frame_ns, int* x, int* y);
    static void SetSmooth(bool on);
    static void DamageLastSoftware();
    // where the software arrow was last drawn; false when none is drawn.
    static bool LastSoftwarePos(int& x, int& y);
    // count of software arrow position changes; a frame that saw no change can
    // read the back buffer as it is (the compositor's morph keep).
    static unsigned int SoftwareMoveSeq();
    static bool CursorVisible() { return cursor_visible; }
    static void SetRawMode(bool enable);  // 1:1 pointer, no accel
    static void SnapshotUserConfig();    // keep tuning across a resume re-init
    static void RestoreUserConfig();
    static bool DevSelfTest();           // kurono.devself=1
    // gfx bench only: on = the left button state comes from `left` and a
    // pending press edge from `click`, not from the device.
    static void BenchButton(bool on, bool left, bool click);
    static void BenchRightClick();   // one injected right click, for the gfx oracle
    static int mx, my;
    
    // touchpad/scroll configuration
    static void SetTapToClick(bool en);
    static void SetTwoFingerScroll(bool en);
    static void SetEdgeScroll(bool en);
    static void SetPalmRejection(uint8_t thr);
    static void SetAcceleration(uint16_t mul);
    static void SetDeadzone(uint8_t px);
    static void SetSensitivity(uint16_t mul);
    static void SetNaturalScroll(bool en);
    static void SetButtonMap(uint8_t left, uint8_t right, uint8_t middle, uint8_t x1, uint8_t x2);
    // advanced precision settings
    static void SetRawInput(bool enable); // disable acceleration for gaming
    static void SetHighPrecision(bool enable); // 1000hz polling if available
    static void SetDPIScaling(uint16_t dpi_x, uint16_t dpi_y); // dpi adjustment
    static void SetAccelerationCurve(uint8_t curve_type); // 0=linear, 1=quadratic, 2=cubic
    static void SetScrollPrecision(uint8_t precision); // higher precision scrolling
    
    // enhanced touchpad gestures
    static void SetThreeFingerScroll(bool en);
    static void SetFourFingerGestures(bool en);
    static void SetPinchZoom(bool en);
    static void SetRotateGesture(bool en);
    
    // polling and performance
    static void SetPollingRate(uint16_t hz); // 125, 250, 500, 1000hz
    static uint16_t GetPollingRate();
    static void SetSmoothingLevel(uint8_t level); // 0-10, 0=none, 10=max
    
    // advanced device detection
    static void DetectExtendedCapabilities();
    static bool HasCapability(uint32_t capability_flag);
    static void PrintDeviceInfo();
    
    // gaming features
    static void SetDPIProfile(uint8_t profile_num, uint16_t dpi);
    static void SwitchDPIProfile(uint8_t profile_num);
    static uint8_t GetCurrentDPIProfile();
    
    // performance metrics
    struct PerformanceStats {
        uint32_t packets_processed;
        uint32_t events_generated;
        uint32_t avg_polling_rate;
        uint32_t max_jitter_us;
        uint32_t precision_errors;
    };
    static const PerformanceStats& GetPerformanceStats();
    
    static DeviceType GetDeviceType();
    static void SetAutoDraw(bool enable);

    // usb hid: decode a boot-protocol mouse report and inject motion/button
    // events through the same ring as the ps/2 path.
    static void ProcessUSBReport(const uint8_t* report, int len);
    static void ProcessUSBReport(const uint8_t* report, int len, bool injected);
    static void ProcessUSBReport(const uint8_t* report, int len, bool injected, const int* pad_px);
    static void ProcessInjectedReport(const uint8_t* report, int len);   // kld pointer bridge
    // the touchpad (kld_touch.cpp): pixels and buttons as they are, without the mouse's
    // speed settings; scrolling in 1/120 notch, + = right and down
    static void PadMove(int dx, int dy);
    static void PadButtons(uint8_t mask);
    static void PadScroll(int h, int v);
    static void PadScrollEnd(int vh, int vv);
    static void PadTouch();                  // a finger came down: momentum stops
    static bool TakePadTouch();
    static void TakePadScrollSpeed(int* vh, int* vv);
    static int  TakeFingerH();
    static void PokePump();                  // something for the gui's finger pump
    static void KeepPump();                  // pump again with the next frame, without waking
    static bool RealMouseSeen();             // a usb mouse that has moved is plugged in
    static void ForgetRealMouse();
    static bool ScrollInverted() { return invert_scroll; }
    static void ProcessUSBAbsReport(const uint8_t* report, int len);  // usb tablet (absolute)
private:
    static void Out(uint16_t p, uint8_t v);
    static uint8_t In(uint16_t p);
    static void WriteCmd(uint8_t c);
    static void WriteMouse(uint8_t c);
    static bool ExpectAck(int timeout_us);
    static bool CommandArg(uint8_t cmd, uint8_t arg);
    static uint8_t ReadID();
    static bool WaitInputBufferClear(int timeout_us);
    static bool ReadAuxByte(uint8_t& value, int timeout_us);
    static bool SendMouseByteAwaitAck(uint8_t value, int timeout_us, int max_attempts);
    static bool ReadControllerConfig(uint8_t& cfg);
    static bool WriteControllerConfig(uint8_t cfg);
    static bool ResetDevice(uint8_t& device_id);
    static void FlushOutput();
    static uint32_t BgAt(int x, int y);
    static void ClearAt(int x, int y);
    static uint8_t MapButtons(uint8_t hw);
    static DeviceType DetectDeviceType();
    static void InitVirtualBoxIntegration();
    static bool PollVirtualBoxAbsolute();
    static void InitVMwareIntegration();
    static bool PollVMwareAbsolute();
    static void EmitHostAbsoluteSample(int new_x, int new_y, uint8_t hw_buttons, int wheel_delta);
    static void RingPush(const Event& e);
    static void FlushPendingMotion();   // deliver coalesced motion/wheel to the ring
    
    static int lastx, lasty;
    static uint8_t pkt[8];
    static uint8_t pkt_i;
    static bool left_down;
    static bool right_clicked;
    static uint8_t buttons;
    static uint8_t prev_buttons;
    static uint8_t packet_len;
    static bool has_scroll;
    static bool has_xbuttons;
    static bool cursor_visible;
    static uint16_t speed_mul;
    static bool invert_scroll;
    static bool tap_to_click;
    static bool two_finger_scroll;
    static bool edge_scroll;
    static uint8_t palm_threshold;
    static uint16_t accel_mul;
    static uint8_t deadzone_px;
    static uint16_t sensitivity_mul;
    static bool natural_scroll;
    static uint8_t map_left;
    static uint8_t map_right;
    static uint8_t map_middle;
    static uint8_t map_x1;
    static uint8_t map_x2;
    static DeviceType device_type;
    static bool abs_mode;
    static uint8_t abs_proto;
    static int last_absx;
    static int last_absy;
    static int abs_maxx;
    static int abs_maxy;
    static int scroll_rest;
    static bool auto_draw;
    static Event events[256];
    static uint16_t ev_head;
    static uint16_t ev_tail;
};
