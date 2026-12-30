// platform self-test entry (kurono.platformtest=1).
#pragma once
#include "../kernel/types.h"

namespace PlatformTest {
int  Run();                                  // returns the number of failures
void Register(const char* name, bool ok);    // one verdict line from another module's test
// the other platform modules' offline checks, run after the core ones.
typedef void (*TestFn)();
extern TestFn kExtra[];
extern const int kExtraCount;
}

// end of file.
