#pragma once
#include "../kernel/types.h"
#include "../hal/hal.h"

// a hardware write watchpoint on a user virtual address, set with kurono.dbgwatch.
// every write traps and goes into a small ring, and suspicious values are logged at
// once. kurono.usnap dumps the ring.
namespace DbgWatch {
    void Arm(uint64_t va0, uint64_t va1);
    void ApplyThisCpu();                     // load DR0/DR1/DR7 on this cpu (tlb ipi path)
    bool OnDebugTrap(InterruptFrame* f);     // vector 1; true if it was ours
    void Dump(const char* why);
    bool Armed();
}

// end of file.
