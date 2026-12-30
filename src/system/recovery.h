// Kurono Recovery is a boot mode of the same kernel, entered by the loader, two
// failed boots, R or F8, or a repeat panic. it has no desktop, and its pages cover
// repair, disk check, shell and boot flags. kurono.mode=recovery selects it and
// kurono.recovery.page=<name> opens a page.
#pragma once
#include "../kernel/types.h"

namespace Recovery {
// reason: 0 unknown, 1 asked, 2 two failed boots, 3 key held, 4 repeat panic,
// 5 recovery itself failed (text menu), 6 the kernel's own decision.
[[noreturn]] void Run(int reason);        // 7: the rebuild chosen on the fault screen
// a record from KPANIC.LOG in plain words, for the fault screen. rec may be null.
// failed_starts: it is about starts that did not work, not about one crash.
const char* Describe(const char* rec, bool freeze, bool failed_starts = false);
// the plain blue text menu used as a loop guard and as the fallback when the
// full ui cannot start. never returns.
[[noreturn]] void RunTextMenu(int reason);
}

// end of file.
