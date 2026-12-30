#pragma once
#include <stdint.h>
// while a new kernel is on trial the disk stays as the old one left it: every nvme write goes to
// a list in memory, in order, and reads see it. kept: the list is written in that order, flushes
// included. not kept: it is gone with the kernel.
namespace HotHold {
void Begin();
bool On();
// 1 taken, 0 refused (no room), -1 not on any more: write it to the disk
int  Write(uint64_t lba, uint32_t count, uint32_t lbasz, const void* buf);
int  Flush();                                            // the same answers
bool Patch(uint64_t lba, uint32_t count, uint32_t lbasz, void* buf);   // after a read. false: read again
bool Commit();                                           // false: the disk refused a write
bool RefuseOther(const char* disk);                      // sata, usb: true while on
uint64_t Bytes();
uint32_t Writes();
}
