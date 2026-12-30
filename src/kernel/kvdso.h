#pragma once
#include "types.h"

// the timer tick writes monotonic and realtime into this shared page under a
// seqlock. it is mapped read-only below the vdso so musl reads the clock without a syscall.
namespace KernelVdso {
    // allocate + zero the shared time page and prime it. safe to call once
    // after the timer clock is up.
    void Init();
    // refresh the time page from the monotonic + realtime clocks. called from
    // OnTimerTick (irq context) - must stay cheap + lock-free (a seqlock write,
    // no heap/kvfs/port-io).
    void Tick();
    // physical address of the time page (== kernel ptr, low ram is identity
    // mapped) so ld-kurono can map it read-only into a user address space. 0 if
    // not yet initialized.
    uint64_t TimePagePhys();
    bool Ready();
}

// end of file.
