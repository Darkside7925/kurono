// screen_power: screen off, lock and wake. what turns the screen off: no key or pointer for the
// minutes set in ui.conf (power.off_ac, power.off_battery, 0 = never), closing the lid (power.lid),
// the power button when power.button says so, and Sleep. off means a black picture, nothing composited
// and the live wallpaper stopped. the first key or pointer move only wakes it. programs keep running.
#pragma once
#include "../kernel/types.h"

namespace ScreenPower {

enum LidAction    : int { LID_NOTHING = 0, LID_OFF = 1, LID_SLEEP = 2, LID_SHUTDOWN = 3 };
enum ButtonAction : int { BTN_SHUTDOWN = 0, BTN_OFF = 1, BTN_NOTHING = 2 };

void SetIdleAllowed(bool on);
void SetPauseApps(bool on);          // kurono.sleep=idle
// this session signed itself in: nobody typed the password, so nobody may know
// it. the screen still goes off, only the lock is left out.
void SetAutoSignedIn(bool on);

void NoteInput();                    // a key went down (input path, any cpu)
bool IsOff();
bool LockPending();                  // asked for, not up yet: no picture of the desktop now
bool PromptBlocked();                // off, locking or locked: a question waits for the screen
uint32_t IdleMs();                   // since the last key or pointer move
bool LocksWhenOff();                 // the screen coming back would ask for the password
void Wake(const char* why);
void RequestOff(const char* why, bool sleep);
void RequestLock();                  // the lock button, super+l: always locks
void LidChanged(bool open);
void PowerButton();                  // one press of the acpi power button

void Tick();                         // once a second, any worker: the idle timer
// gui loop, top of a frame, no lock held. true: start the frame over.
bool GuiGate();
// the lock screen's own loop. true: the screen was off, draw everything.
bool LockGate();

void SetTest(const char* steps);
void BootTestEntry();

}  // namespace ScreenPower

// end of file.
