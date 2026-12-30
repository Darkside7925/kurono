#pragma once
#include "../kernel/types.h"
// the drag log: numbers from real window drags. they are kept in fixed memory while
// a drag runs and written to the log after it ends. all calls come from the gui
// thread.
namespace DragLog {

void SetOn(bool on);   // kurono.draglog=0 turns it off
// once per presented frame, before frame_cost clears its sections. sec: cycles per FrameCost::Sec.
void Frame(uint64_t render_ns, uint64_t present_ns, bool full, int passes, uint64_t area_px, const uint64_t* sec);
void Input(uint64_t delay_us);                 // pointer sample to present, this frame
void Why(int why, const char* name);           // one pass decision of this frame, 0 = ran
void Wayland(uint64_t cycles);                 // time drawing a program's window, this frame
void WallShown(uint32_t dec_us);               // a new wallpaper picture reached the screen

}  // namespace DragLog
