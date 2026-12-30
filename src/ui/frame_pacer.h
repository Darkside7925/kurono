#pragma once
#include "../kernel/types.h"

// the frame pacer decides the rate the gui composites at. the cap comes from
// kurono.hz=N or the display setting, and the rate is the minimum of that, what the
// machine sustains and the highest lit output. never below 60.
namespace FramePacer {

// the detected panel refresh in millihertz and where it came from ("igpu",
// "vga", "default"). called once at boot; 0 means unknown.
void SetPanelMilliHz(uint32_t mhz, const char* source);
uint32_t PanelHz();
uint32_t PanelMilliHz();
const char* PanelSource();

// kurono.hz=N (0 = none). overrides the persisted setting.
void SetCmdlineHz(uint32_t hz);
uint32_t CmdlineHz();

// re-read display.refresh_mode / display.vsync and recompute the cap.
void ReloadConfig();

// the lit outputs (or their refresh) changed: re-clamp the cap to the highest
// refresh a pipe can actually show.
void OutputsChanged();

// Settings: 0 = auto, else a fixed cap. persists display.refresh_mode.
void SetMode(uint32_t hz);
uint32_t Mode();

// battery saver: a session-only cap on top of the configured one, 0 = off.
// gui thread. the pacer never goes below 60, so the agreed cap is 60 Hz.
//
void SetSaverCap(uint32_t hz);

// the ceiling the policy allows and the rate actually paced now.
uint32_t CapHz();
uint32_t CurrentHz();

// frame period of CurrentHz() in nanoseconds (exact, no 1 ms rounding).
uint64_t PeriodNs();

// the three pacing experiments, all off by default
// kurono.pace.hold=1: never step the rate down for isolated slow frames (a
// consecutive-miss streak is required) and recover faster. see the policy.
void SetHold(bool on);
// kurono.pace.even (default on): only rates that divide the panel rate, stepped
// on frame cost; =0 is the old ladder and rule.
void SetEven(bool on);
bool Hold();
// kurono.pace.spin=1: spin the last ~200 us of the deadline wait on the tsc
// instead of yielding, so the frame starts within a few us of its deadline.
void SetSpin(bool on);
bool Spin();
// kurono.pace.vsync=1: anchor the deadline grid to the display's last vblank /
// flip latch when a backend reports one (no-op without a source, e.g. qemu).
void SetVsyncLock(bool on);
bool VsyncLock();
// the backend's vblank/flip-latch timestamp (the tsc clock FramePacer::NowNs
// uses). intel_accel calls this when it sees PLANE_SURFLIVE take the flip.
void NoteVblank(uint64_t ns);
// true when the next deadline can be phased on a recent vblank; *due is it.
bool PhaseLockDue(uint64_t now_ns, uint64_t period_ns, uint64_t* due);
// a display that says exactly when its last vertical blank began and how long a refresh
// is (the direct flip reads both from the chip). while one is set every frame starts
// right after a vblank: at the panel's rate one frame per refresh, at a lower rate on
// the refresh nearest to the even grid, never two in one. kurono.pace.vsync=0 stays on
// the free grid.
typedef bool (*VblankSource)(uint64_t* at_ns, uint64_t* refresh_ns);
void SetVblankSource(VblankSource fn);
// kurono.pacetrace=1: one [pace] line per second with the real deficit and the
// wake lateness (turned on automatically by hold/spin).
void SetPaceTrace(bool on);

// monotonic tsc clock in ns for the gui loop's pacing.
uint64_t NowNs();

// called after each composited frame. only real, continuous desktop frames with work
// count as load; an idle gap is not a miss, and an all-idle window counts as spare
// capacity so the rate can recover.
void OnFrame(uint64_t cost_ns, uint64_t late_ns, bool continuous, bool real, bool work);

}  // namespace FramePacer

// end of file.
