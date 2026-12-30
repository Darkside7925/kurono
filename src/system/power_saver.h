// power_saver: battery saver state machine, the 20/10/5 % low-battery warnings
// and the critical 60 s countdown. one kernel process samples the battery (not
// interrupt context) and the gui thread applies the frame cap and the wallpaper
// pause. side effects, all real code that exists: the POWERSAVE cpufreq plan,
// live wallpaper paused, frames capped at 60 Hz, kupdate's background poll
// deferred 60 s -> 300 s, backlight dimmed by 15 %.
#pragma once
#include "../kernel/types.h"

namespace PowerSaver {

    enum CriticalAction : uint8_t {
        CRIT_NONE     = 0,   // warn only, no countdown
        CRIT_SLEEP    = 1,
        CRIT_SHUTDOWN = 2,
    };

    // boot (kurono_kernel.cpp): ui.conf keys once UIConfig is up, then spawn.
    void LoadSettings();
    void Start();
    // gui thread, once a frame: applies the frame cap and the wallpaper pause
    // when the state changed. cheap when nothing is pending.
    void GuiTick();
    // the sampler step: battery read, threshold edges, saver decision, countdown,
    // history sample. safe from a kernel process; never blocks a lock.
    void Tick();

    bool On();                 // EFFECTIVE: manual or auto, and discharging
    bool Manual();
    bool Auto();
    int  Threshold();

    void SetManual(bool on);
    void SetAuto(bool on);
    void SetThreshold(int pct);

    CriticalAction GetCriticalAction();
    void SetCriticalAction(CriticalAction a);

    // the 60 s countdown state for the panel SN draws.
    bool CriticalActive();
    int  CriticalSeconds();
    void CancelCritical();

    // for the page's "what is really on now": the backlight dim applied, and
    // the applied actions joined by '|' ("" when the saver is off).
    bool Dimmed();
    void Describe(char* out, int cap);

    // boot self-tests / screenshot aids.
    void BootTestEntry();
    void BootSeedEntry();
    void BootNotifyEntry();                 // kurono.batttest=notify: a fresh 20 % toast
    void SetCriticalActionBoot(CriticalAction a);   // kurono.battcrit=N, not saved

}  // namespace PowerSaver

// end
