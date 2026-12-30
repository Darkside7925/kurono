#pragma once
#include <stdint.h>
// a kernel swap that nobody was asked about (workshop.swap_ask=0): when it may happen, when
// it has to wait, what was tried before, and the list the user reads in the morning.
// Everything is kept in ~/.kurono/hotswap as text: history and hold.
namespace HotCare {
bool Asks();                                                  // Settings: ask before a kernel swap
bool FromClaude();                                            // the caller, or a parent of it, is claude

bool Held(char* why, int max);                                // the user does not want a swap right now
int  Hold(int argc, const char** argv, char* out, int mx);    // [reason ...] [for] [3h|45m|2d]
int  Release(char* out, int mx);

bool FailedBefore(uint64_t build, char* why, int max);
int  FailsInARow();
// something it has to wait for. alone: nobody was asked, so unsaved work and somebody at the pc count too
bool Wait(bool alone, char* why, int max);

void Write(const char* kind, uint64_t build, uint32_t ms, const char* what, const char* why);   // in, back, stop
int  List(char* out, int max, int lines);                     // newest first, for people
uint32_t Changes();                                           // counts up when the list changes
}
