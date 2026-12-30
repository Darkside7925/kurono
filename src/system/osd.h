// osd: on-screen indicators. one small, thread-safe event API the system side
// calls when a value changes (volume, mute, brightness, lock keys, layout, the
// wi-fi key); the UI polls Peek() in the overlay pass and draws the pill. nothing
// here draws, allocates, blocks or touches the window manager: Show() only
// records the latest state under a short irq-safe spinlock and asks for a frame.
//
#pragma once
#include "../kernel/types.h"

namespace Osd {

// stable int values: the UI includes this header, so both sides agree.
enum Kind : int {
    KIND_NONE = 0,
    KIND_VOLUME,
    KIND_MUTE,
    KIND_MIC,
    KIND_BRIGHTNESS,
    KIND_KBD_BACKLIGHT,
    KIND_CAPS,
    KIND_NUM,
    KIND_SCROLL,
    KIND_LAYOUT,
    KIND_WIFI,
    KIND_AIRPLANE,
    KIND_COUNT
};

struct State {
    bool     have;          // something was shown at least once
    bool     active;        // now < update_ms + duration_ms
    int      kind;          // Kind
    int      value;         // 0..100 for VOLUME / BRIGHTNESS / KBD_BACKLIGHT, else -1
    bool     on;            // MUTE/MIC/WIFI/AIRPLANE/CAPS/NUM/SCROLL: true = on/muted;
                            // VOLUME: true = not muted
    char     label[32];     // LAYOUT: the layout display name; else ""
    uint32_t age_ms;        // now - update_ms
    uint32_t born_ms;       // episode start: the in-animation origin; a second press
                            // of the same kind updates in place and does NOT move it
    uint32_t update_ms;     // last Show: the deadline is update_ms + duration_ms
    uint32_t duration_ms;   // 1500 normally, longer for the demo/show boot flags
    uint32_t seq;           // +1 on every accepted Show (draw on change)
};

// Record one indicator event. Safe from any cpu and from the input path: one
// short irq-safe spinlock, no allocation, no blocking; then MarkUIDirty() and
// RequestFrameAt() so the UI gets a frame. A no-op while osd.enabled = 0.
void Show(Kind kind, int value, bool on, const char* label);

// Convenience wrappers.
void ShowVolume(int pct);              // on = (pct > 0) is advisory; mute is a kind of its own
void ShowMute(bool muted);
void ShowMic(bool muted);
void ShowBrightness(int pct);
void ShowKbdBacklight(int pct);        // no driver for it in the tree yet, only the API and a demo
void ShowLock(Kind lock, bool on);     // KIND_CAPS / KIND_NUM / KIND_SCROLL
void ShowLayout(const char* name);
void ShowWifi(bool on);
void ShowAirplane(bool on);

// Drop the indicator now (osdtest only; not wired to a key).
void Hide();

// Snapshot for the UI. Thread-safe. Returns out->have.
bool Peek(State* out);

// ui.conf state (live; false before LoadSettings).
bool Enabled();
int  Position();                       // 0 = bottom centre, 1 = top centre

// Lock-free last sequence, for a cheap "did anything change" check before Peek.
uint32_t Serial();

// Read osd.* once at boot (kurono_kernel.cpp) and allow Show() from then on.
void LoadSettings();

// Boot self-tests / screenshot helpers.
void BootTestEntry();                  // kurono.osdtest=1
void BootShowEntry();                  // kurono.osdtest=show:<kind>[:<value>]
void BootDemoEntry();                  // kurono.osdtest=demo

}  // namespace Osd

// end
