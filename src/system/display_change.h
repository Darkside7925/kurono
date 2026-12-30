#pragma once
// one place that changes the screen setup and can take it back. a change that could
// leave no picture is applied by the kernel, which waits 15 seconds for confirmation
// and then reverts by itself. other programs ask through the action gate.
#include "../kernel/types.h"
#include "../drivers/outputs.h"

namespace DisplayChange {

const int KEEP_MS = 15000;

struct Plan {                      // by output slot (Outputs::Get)
    int  primary;
    bool on[OUTPUT_MAX];
    int  ax[OUTPUT_MAX], ay[OUTPUT_MAX];
    int  w, h;                     // resolution of a single screen, 0 = as it is
    int  hz;                       // rate of the monitor on the external port, 0 = as it is
};

enum Answer { NONE = 0, ASKING, APPLIED, REFUSED };   // of the last Request

bool   Request(const Plan& p);     // false: not even asked
Answer Result();
void   Settle();                   // the page has shown the answer
int    Left();                     // ms until it goes back, 0 = nothing waits
void   Keep();                     // for good, and saved
void   Undo();                     // now
bool   Numbers();                  // they are up: the frame under them has to be a whole one
void   Identify();                 // the number of each screen, on each screen
int    Brightness(int slot);       // 10..100
void   SetBrightness(int slot, int pct, bool save);

#if !defined(KUI_BACKEND_WAYLAND)
int    Seq();
void   Tick();                     // gui loop, once per composed frame
void   RestoreModeAtBoot();        // the resolution of a single screen, after DisplayManager::Init
void   RestoreAtBoot();            // what was kept, when the same screens are there
#else
void   Verdict(int v);             // the service's answer to display.apply
#endif

}  // namespace DisplayChange
// end of file.
