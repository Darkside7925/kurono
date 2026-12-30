#pragma once
#include <stdint.h>
#include "hot.h"
// kernel hot swap on kurono's side: a new kernel takes over without the firmware and proves
// itself within 20 s, or the keeper starts the old one again.
struct InterruptFrame;

namespace HotSwap {
// every start
void Early(uint64_t magic, uint64_t mbi);     // first lines of kernel_main
void ParseBoot(const char* cmdline);
bool Warm();                                  // this kernel was started by the keeper, not by the firmware
bool OnTrial();                               // and has not proved itself yet
bool Watched();                               // on trial or in the minute after it: a crash brings the old one back
bool Returned();                              // the new one failed, this is the old one again
bool WasLocked();                             // the screen was locked when the swap began
const char* SignedIn();                       // who was signed in before, nullptr = nobody
void Reserve();      // the memory a swap needs below 4 gb, once at the start
void StartWorker();                           // scheduler and gui are up
void NoteDesktop();                           // the desktop painted

// the ways back. they do not return while a trial runs and do nothing otherwise
void Fail(uint32_t cause, const char* why);
void Tick(uint32_t cpu);
bool OnNmi(InterruptFrame* f);

// the swap itself
bool Going();                                 // the restart sequence belongs to this swap now
void Cancelled();                             // the user cancelled the swap
void CancelWaiting();                         // a normal power action ends a swap that only waits
void HoldPicture(bool on);
bool PictureHeld();
bool Go();                                    // end of the restart sequence. returns only when it could not
int  Command(int argc, const char** argv, char* out, int mx);   // kos swap kernel ...
uint64_t BuildOf(const char* path);           // the build number of a kernel file, 0 when it is none
bool Break(const char* name);                 // kurono.hot.break=NAME, only in a test
}
