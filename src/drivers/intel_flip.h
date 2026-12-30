#pragma once
#include "../kernel/types.h"

// the direct page flip (kurono.igpu.flip=1) sends a finished buffer with one
// PLANE_SURF write at vblank. damaged lines use clwb, or clflushopt with
// kurono.igpu.flip.flush=opt. kurono.igpu.fliptest=1 runs it in a vm.

// a live wallpaper on its own plane would stop the whole screen being composed again for
// every wallpaper frame. it needs the PLANE_* registers, new watermarks (skl_watermark.c),
// double the memory bandwidth (intel_bw.c checks it) and a compositor that keeps alpha.
// the gain only shows while a live wallpaper plays.

namespace IntelFlip {

void Boot(const char* cmdline);        // reads the flags. silent without one
bool Wanted();
bool Active();
bool Busy();                           // the gui loop should call Service soon
void Service(bool gui);                // framebuffer lock held, between two frames
void Off(const char* why);             // any thread; the gui loop carries it out
int  On(char* out, int maxo);
// a full screen error picture draws into the firmware framebuffer: show that
// surface now. the next present takes the screen back.
void YieldScreen();
void PanicRestore();                   // raw register write, no lock, no log
bool Settle(uint32_t max_ms);          // test rig: wait until the newest picture is shown

bool FrontBuffer(const uint8_t** p, uint32_t* pitch, int* w, int* h, bool* standin);
void AddTotals(uint64_t* bytes, uint64_t* flips, uint64_t* full, uint64_t* held);
void TakeStats(uint32_t* flips, uint32_t* held, uint32_t* fails, uint64_t* kb, uint64_t* cycles, uint32_t* latch_max);
bool StatusLine(char* out, int maxo);

}  // namespace IntelFlip

// end of file.
