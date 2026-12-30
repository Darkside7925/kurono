#pragma once
#include "../kernel/types.h"

// the damage oracle, enabled by kurono.gfx.oracle=1. it plays a scripted desktop
// scenario, then re-renders a frame and compares pixels with the back buffer and
// the screen (or kurono.igpu.fliptest=1). it never writes to the display.
namespace GfxOracle {

void Configure(bool on, bool shots, int soak_secs, bool quick, bool firefox);
void SetKillTest(bool on);   // kurono.gfx.oracle.killtest=1
void SetToneTest(bool on);   // kurono.gfx.oracle.tone=1: night light while programs end
void SetWlTest(bool on);     // kurono.gfx.oracle.wl=1: wayland windows under, over and as the dragged one
void SetDrawTest(bool on);   // kurono.gfx.oracle.draw=1: icons, windows over them, full screen
bool Running();
// gui loop, top of each iteration: scripted pointer, clicks and ui actions.
void Tick();
// gui loop, after the frame was presented, framebuffer lock held.
void AfterPresent();

}  // namespace GfxOracle

// end of file.
