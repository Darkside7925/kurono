#pragma once
#include "../kernel/types.h"

// the kintsugi animation cracks and mends the emblem with gold, then blooms into
// the desktop. formation and hold run on one ap, and the gui takes over as an overlay.

namespace BootAnim {

// bsp, where the old splash drew. mode: 0 = off (caller draws the old splash),
// 1 = full, 2 = fast tail. returns true when the animation owns the screen.
bool Start(int mode);

// test hooks (kurono.bootanim.hold=MS / kurono.bootanim.early=MS): show the
// hold loop of a slow boot or the formation warp of a fast one.
void SetTest(int hold_ms, int early_ms);

// kurono.bootbar=live: show the loading bar while loading (the default hides it
// until the end, then fills and fades it).
void SetLiveBar(bool on);

// bsp: a real boot stage was reached (0..95 %); drives the loading bar. pause,
// resume and the gui takeover add their own steps, and the bar only completes
// when the gui is up.
void Progress(int pct);

// ap dispatch loop hook. cheap when there is nothing to do; when a job is
// posted one ap claims it and renders until the gui takes over.
bool ApPending();
void ApService();

// bsp: stop the ap from touching the back buffer around display
// reconfiguration (ui scale, desktop layout), and let it continue after.
void Pause();
void Resume();

// gui process, once at entry: take the screen over from the ap.
void GuiTakeover();

// true while the overlay still has frames to draw (keeps the gui loop busy).
bool Active();

// true while the boot scene hides the whole desktop, so the gui loop can skip
// composing a desktop nobody sees (it is needed again before the reveal).
bool CoversScreen();

// the shutdown and restart film: the desktop blurs to black, the emblem appears and
// its gold drains away. a request during the boot film waits. action 0 waits and
// powers off, action 1 halts once black; false when animations are off.
bool StartShutdown(int action);
bool ShutdownDone();
// abort a shutdown that has not powered off yet, so the desktop can be shown
// again (a failed user-data save asks before continuing).
void CancelShutdown();

// gui frame: composite the overlay into the back buffer, after the desktop
// and cursor were drawn and right before the present. no-op when inactive.
void Composite();

}

// end of file.
