// the fault screen shown after kurono stopped. it picks one of four KURONO root pictures (FBEND,
// FDOOR, FSHELTER, FPOOL) or falls back to plain text. kurono.faultscreen=0 is old;
// kurono.faultscreen=bend|door|shelter|pool picks one, and kurono.faultscreen.show=1 shows it.
#pragma once
#include "../kernel/types.h"

namespace FaultScreen {
enum Choice { TOOLS, RESTORE, REBUILD, OFF };     // OFF: only from a drill

void Parse(const char* cmdline);
bool On();
// what the last start died of, for the screen before the desktop
void NoteStop(const char* details);
bool Drilling();   // the "hacked" drill holds the keyboard on purpose
bool Noted();
bool Wanted();
// auto_ms: goes on with RESTORE by itself when no key came for so long, 0 = never.
// comes back when the animation of the choice is over; "shut down" does not come back.
// again: REBUILD did not work, this is why.
Choice Show(const char* details, uint32_t auto_ms, const char* again = nullptr);
const char* Details();
// between the steps of a rebuild: part 0..4096 is done. draws for a moment.
void Step(uint32_t part);
void Finish();              // the rebuild's last light
// the hypervisor (kurono.hyper=1) shows it itself when this kurono dies: a place, some
// memory and the way to switch off go down to it once.
void HandToHypervisor();
void Close();               // gives the memory back

// the command "hacked": a drill. the running desktop goes dark and one of the places tells of
// a break-in; nothing is stopped, restore goes back to the desktop as it was. place: 0..3 in the
// order above, -1 = any.
bool AskBreach(int place);
bool BreachGate();          // top of the gui loop, no lock held: runs the drill, true = it ran

extern volatile int g_job;
void ApService();           // idle cpus draw rows
inline bool ApPending() { return g_job != 0; }
}
