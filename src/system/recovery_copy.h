// recovery_copy keeps a known-good kernel EFI apart from updater slots, stored as
// KRECOV.EFI and KRECOV.TAG in the KURONO root. the tag is written last.
#pragma once
#include "../kernel/types.h"

namespace RecoveryCopy {
// true when the copy and its tag exist in the KURONO root.
bool Present();
// copy a known-good kernel EFI now. src = a KVFS path or an 8.3 root name,
// or null for the confirmed slot (KBOOT.CFG last_good / current). msg gets one
// line. true on success.
bool Refresh(const char* src, char* msg, int cap);
// make the copy when it is missing; safe from a kernel process, no-op when
// present or when no source is reachable.
bool RefreshIfMissing();
// shell `kos recovery status|refresh [src]`.
int  Command(int argc, const char** argv, char* out, int mx);
}

// end of file.
