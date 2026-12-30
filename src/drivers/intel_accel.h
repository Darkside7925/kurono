#pragma once
#include "../kernel/types.h"

namespace IntelAccel {

// boot entry gated by kurono.igpu.accel=1. the self-test logs PASS or FAIL, and
// both pipes stay ready but hidden; kurono.igpu.accel.noptefb=1 turns pte_fallback off.
int Boot(bool enabled, bool pte_fallback, uint64_t fb_phys, uint32_t fb_w, uint32_t fb_h, uint32_t fb_pitch);

// runtime control for the `gpuaccel` shell command. on re-runs the enable
// and self-test, off restores every register this module changed.
int Enable(char* out, int maxo);
int Off(char* out, int maxo);
int Status(char* out, int maxo);
int SelfTest(char* out, int maxo);

// zero-copy present (kurono.igpu.zerocopy=1, requires accel) renders into a
// write-back ram buffer, and multi output maps the virtual desktop into a ggtt window.
int ZeroCopyBoot(bool requested);
int ZeroCopyEnable(char* out, int maxo);
void ZeroCopyDisable();
bool ZeroCopyActive();
// [gui] report: commits and commit failures since the last call.
void TakeZeroCopyStats(uint32_t* commits, uint32_t* fails);

// the double-buffered flip is selected by kurono.igpu.flip.copy=1, because
// kurono.igpu.flip=1 takes the direct path. it needs kurono.igpu.accel=1, and
// kurono.igpu.fliptest=1 runs it against a stand-in scanout.
int FlipBoot(bool requested, bool qemu_test);
int FlipEnable(char* out, int maxo);
void FlipDisable(const char* why);
bool FlipActive();
// a deferred flip or a re-arm is waiting: the gui loop should call
// FlipService (with the framebuffer lock) instead of sleeping long.
bool FlipBusy();
void FlipService(bool gui = false);   // gui: called by the gui loop between two frames
// cumulative flip counters, never reset: bytes copied into the flip buffers,
// flips, flips that copied the whole slice, deferred flips, flip list merges.
// read by the gfx oracle.
struct FlipTotals { uint64_t bytes, flips, full_flips, defers, merges, max_list; };   // max_list: the longest flip rect list
void GetFlipTotals(FlipTotals* out);
void SetFlipFanout(int n);   // test hook: split every flip rect into n strips, forces the flip list to overflow
// the flip buffer last sent to the scanout of the first pipe, which is ordinary ram the cpu can
// read (no ggtt readback): pointer, pitch, size, and whether it is the qemu stand-in. false when
// no single full-screen flip pipe is running. read by the gfx oracle.
bool FlipFrontBuffer(const uint8_t** p, uint32_t* pitch, int* w, int* h, bool* standin);
// [gui] report counters since the last call.
void TakeFlipStats(uint32_t* flips, uint32_t* defers, uint32_t* fails, uint64_t* copy_kb,
                   uint64_t* copy_cycles, uint32_t* latch_max_us);

// what the direct flip (intel_flip.cpp) takes from here: the one plane it may move,
// read and checked, ggtt entries for its buffers, and the panic hook.
struct FlipPlane { uint32_t pipe, ctl, surf, stride, w, h; };
bool FlipProbePlane(FlipPlane* o, char* why, int whylen);
bool GgttMapScanout(uint64_t phys, uint32_t npte, uint64_t scratch, uint32_t* ggtt_out);
volatile uint8_t* Mmio();
bool OtherFlipActive();
void ArmPanicHook();

// ggtt entries for the gt driver out of the flip driver's reserved region,
// under the same rules as a flip window (nobody owns it, no enabled plane or
// cursor references it, old ptes saved, new ptes read back). saved needs npte
// entries.
bool GgttReserve(uint64_t phys, uint32_t npte, int pat_index, uint32_t* ggtt_out, uint64_t* saved);
void GgttRelease(uint32_t ggtt, uint32_t npte, const uint64_t* saved);

// kurono.igpu.accel.wmcalc=1: the cursor ddb carve writes computed primary
// watermarks (all levels) instead of keeping the firmware's levels. call
// before Boot.
void SetWmCalc(bool on);

// true when at least one lit pipe has a working hardware cursor plane.
bool Enabled();

// show the hardware cursor at global desktop (x, y). returns true when the
// hardware cursor consumed the update (the caller must not draw or damage
// for a pure move), false when the software cursor has to draw instead.
// x < 0 hides it. safe to call from the gui loop and the shell pump.
bool CursorUpdate(int x, int y);
// new arrow colours, written into every live cursor plane
void CursorColors(uint32_t line, uint32_t fill);
// show/hide all hardware cursors (Mouse::Show/Hide).
void CursorVisible(bool on);
// turn every pipe's cursor plane off now (raw mmio, never waits for a lock):
// the boot animation hand-off, reboot, shutdown and panic paths. the next
// pointer update shows it again on the pipe under the pointer.
void CursorHideAll();

// gui report support: resets the window counters and returns the tsc cycles
// spent in CursorUpdate. only meaningful while Enabled().
uint64_t TakeGuiStats(uint32_t* hw, uint32_t* sw, uint32_t* fail);

const char* LastError();

bool DevSelfTest();   // kurono.devself=1 command output buffer lifetime

}

// end of file.
