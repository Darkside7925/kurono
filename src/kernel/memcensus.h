#pragma once
#include "types.h"
struct Process;

// kurono.memcensus=1 tags each frame with the allocator caller and reports used
// frames by site and whether any live space maps them, plus heap, page tables and memfd.
namespace MemCensus {
    void Init();                       // after the heap is up; no-op unless the pmm tags are on
    bool Enabled();
    void Report(const char* why);
    void StartPeriodic(uint32_t secs);  // also reports once when free memory drops under the low floor
    void SetLowMemFloor(uint32_t mb);
    void CheckLow();                    // kurono.memcensus.lowmb=N sets the floor, 0 = off, default 24
    void RegionTableFull(Process* owner);   // profile of a full region table (census builds)
}

// end of file.
