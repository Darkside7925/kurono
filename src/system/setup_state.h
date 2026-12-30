// the installer writes SETUP.CFG as pending and restarts. the first boot of the
// installed system sees pending, runs the setup and marks it done; no password goes in the file.
#pragma once
#include "../kernel/types.h"

namespace SetupState {

const int FILE_BYTES = 4096;
const char HEADER[] = "# kurono setup";

enum { NONE = 0, PENDING = 1, DONE = 2 };

// the installer: the record a new install starts with. fw: download the
// driver files this machine needs on the first boot. returns the byte count
// (the file is zero padded to FILE_BYTES).
int FormatPending(bool fw, char* out, int cap);

// the installed system's boot, before the sign-in / autologin decision:
// NONE (no SETUP.CFG: an install from before this, or a non-nvme disk),
// PENDING (first boot: run the first-boot setup), DONE (sign in).
int AtBoot();
// what the pending record asked for (valid after AtBoot)
bool WantsFirmware();

// the first-boot setup is finished: the record becomes "done" in place
// (no allocation, no fat write). false: the disk was busy or the file is
// gone; the next boot then runs the setup again, which notices the account
// that is already there.
bool MarkDone(const char* user, const char* pc);

}  // namespace SetupState

// end of file.
