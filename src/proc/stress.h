#pragma once
#include "../kernel/types.h"

// test flags for the soak; qemu only, off on a real pc.
// kurono.stress.race=SEED: random waits around locks, wakes, frees and tlb, more cpu changes.
// kurono.stress.warp=1: all clocks jump to next timer; =200 jumps at least 200 ms (2 to 900).
// kurono.stress.uptime=SECS: says on so long (32 bit ms end at 4294967).
// kurono.stress.free=MB, kurono.stress.low=MB below 4 gb, kurono.stress.after=SECS (8).
namespace Stress {
    extern volatile bool g_race;
    extern volatile bool g_warp;
    void EarlyInit(const char* cmdline);    // the clock and the processor are known, nothing keeps a time yet
    void Init(const char* cmdline);         // before the kernel processes run
    void Point();                           // a place where another cpu may get in between
    uint32_t Rand();                        // of this cpu's row
    void Idle(uint32_t cpu, bool on);       // a cpu that runs kernel processes is about to halt, or woke
    void TryWarp();                         // cpu 0, interrupts off, right before it halts
    void WarpIpi();                         // on vector 0x42
}
#define STRESS_POINT() do { if (__builtin_expect(Stress::g_race, 0)) Stress::Point(); } while (0)
