#pragma once
#include "types.h"

//  what happens when programs use up the ram. a reserve is kept back for the kernel: once
//  free memory reaches it, a program that wants a new page waits, and the program holding
//  the most memory is closed. before this the page went to whoever asked first and the next
//  one to ask died, which was usually not the one that ate the memory.
namespace OomGuard {
void Start();                       // the watcher thread; kurono.oomguard=0 leaves it off
bool HoldFault();                   // ring-3 fault: true = no page now, take the fault again
uint64_t Reserve();                 // bytes a large file buffer has to leave free
uint32_t Closed();                  // programs closed since boot
}
