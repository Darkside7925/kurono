#pragma once
#include "../kernel/types.h"

// magnifier - a screen zoom the present pass applies on the way to the panel.
// a scaled copy of the composed frame (nearest or bilinear, integer scales are
// pixel-exact) with pan modes, an optional lens around the pointer and an
// optional colour inversion. the scene itself is never zoomed, so the pointer
// stays sharp: the present draws it unscaled after the zoom.
// settings: mag.on, mag.zoom (100..1600 percent), mag.mode (0 follow, 1 push,
// 2 centred), mag.lens, mag.lens_size (20..90 percent of the short side),
// mag.smooth (1 bilinear), mag.invert. see PAIR_NOTES.md for the contract.

namespace Magnifier {

void Init();                 // read the saved settings and apply them; idempotent
bool IsOn();
void SetOn(bool on);         // saved
void Toggle();               // saved

int  ZoomPct();              // target zoom 100..1600 (250 = 2.5x)
int  CurrentZoomPct();       // the spring value, for the menu bar
void SetZoomPct(int pct);    // clamps, starts the spring
void ZoomStep(int dir);      // dir > 0 in, < 0 out; starts the magnifier

int  Mode();                 // 0 follow pointer, 1 push at the edge, 2 centred
void SetMode(int m);
bool Lens();                 // lens mode (a rounded rect around the pointer)
void SetLens(bool on);
int  LensSizePct();          // 20..90, of the shorter screen side
void SetLensSizePct(int pct);
bool Smooth();               // true = bilinear, false = nearest
void SetSmooth(bool on);
bool Invert();               // invert RGB inside the magnified area
void SetInvert(bool on);

// the lens rect in screen coordinates while lens mode is on (false otherwise).
//
bool LensRect(int* x, int* y, int* w, int* h);

// called once per desktop frame: steps the zoom spring and the pan, and asks
// for frames while either is still moving. cheap otherwise.
void Tick();

// the present hook (ds, internal to Graphics/Mouse): true when this frame goes
// through the zoom, and the transform itself; Graphics::SwapBuffers calls these.
bool Active();
void Present();

// the boot self-test (kurono.magtest=1): a known pattern through the same
// resampler the present uses, 2x/3x pixel-exact, invert, pan clamp. pure:
// scratch buffers only, no screen access. true = all checks passed.
bool SelfTest();

// boot flags: kurono.magtest=1|demo, kurono.mag.enable=1. called once at boot.
void ConfigureBoot(const char* cmdline);

}  // namespace Magnifier

// end
