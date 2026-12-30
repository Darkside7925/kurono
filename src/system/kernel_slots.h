// A/B kernel slots: write a new EFI next to the running one as KSLOTA or KSLOTB and mark it as a
// one-boot trial in KBOOT.CFG. if it reaches the desktop for 60 s it becomes default; otherwise
// the loader returns to the previous kernel. slot files get 16 MiB headroom, overwrite in place.
#pragma once
#include "../kernel/types.h"

namespace KernelSlots {
// stage an EFI image (a KVFS path, or an 8.3 KURONO root name such as
// KNEW.EFI). writes a one line result into msg.
bool Stage(const char* source, char* msg, int cap);
// one line on what runs now and what is staged.
void Describe(char* out, int cap);
// shell `kslot status|update [check]|back|stage <src>|previous|recovery`.
int  Command(int argc, const char** argv, char* out, int mx);
}

// end of file.
