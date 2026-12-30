// freeze pauses every linux thread group with SIGSTOP through the job control path and resumes it
// with SIGCONT. KLD containers keep running so one can be restarted. paused marks live in a side
// table, and audio is muted while frozen.
#pragma once
#include "../kernel/types.h"

namespace ProcessFreeze {

// returns the number of thread groups paused. calling it twice is harmless.
int  FreezeAll();
// resume exactly the groups FreezeAll paused (a recycled pid is skipped).
int  ThawAll();
bool Frozen();

}  // namespace ProcessFreeze

// end of file.
