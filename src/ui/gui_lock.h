#pragma once
// g_gui_lock guards the compositor state. the gui kernel proc renders in GUIProcessEntry, between
// Graphics::GuiFrameEnter and GuiFrameLeave. the render reads the wayland per surface shadows, the wm
// window list, the desktop and taskbar state and the graphics damage list. the cross cpu writers of
// that state take this lock too:

namespace GuiLock {
    // this cpu holds g_gui_lock
    bool HeldHere();
    // funrun order checks are live only under kurono.lockcheck=1.
    void Init();
}

// take/release g_gui_lock. recursive per cpu; IF is left as the caller had it
// (the render runs with IF ON inside the gui proc, like the kls body it
// replaces).
void gui_lock();
void gui_unlock();

// true once the gui split is on (the render holds g_gui_lock, not kls).
// kurono.kls.gui=global reverts. read once.
bool gui_lock_enabled();

// RAII: one guard per scope; nested guards on the same cpu are one hold. the
// bool form takes nothing when `on` is false (a path that only needs the lock
// when a condition it checks for holds).
struct GuiLockGuard {
    bool held = false;
    explicit GuiLockGuard(bool on) { if (on && gui_lock_enabled()) { gui_lock(); held = true; } }
    GuiLockGuard() : GuiLockGuard(true) {}
    ~GuiLockGuard() { if (held) gui_unlock(); }
    GuiLockGuard(const GuiLockGuard&)            = delete;
    GuiLockGuard& operator=(const GuiLockGuard&) = delete;
};
