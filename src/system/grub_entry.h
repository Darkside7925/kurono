// add a kurono entry to an installed linux's GRUB menu by writing /boot/grub/custom.cfg on the
// ext4 partition holding /boot. only on a clean ext4 with no pending journal, and only while the
// guest linux is not running. kurono.grubentry=1 shows it until tested.
#pragma once
#include <stdint.h>

namespace GrubEntry {

bool Enabled();
void SetEnabled(bool on);

// Find the installed Linux /boot ext4 partition and its grub.cfg. Nothing is
// written. Returns true and a human reason in `why` either way.
bool Ready(char* why, int cap);

// The explicit action. Inspects, then writes custom.cfg. Returns false and a
// reason on refusal or failure.
bool Write(char* why, int cap);

// The last Write's verdict for the Settings page: -1 not tried, 0 failed,
// 1 written, and its reason. In a ring-3 client these come from the settings
// service's info snapshot, so the page reads them on its next frame.
int LastResult();
const char* LastWhy();

// Test hook (kurono.grubentry=DEV/PART): write onto that nvme partition without
// the install scan. Same safety checks and lift.
bool WritePartition(const char* dev_name, int part_no, char* why, int cap);

// Boot test: `kurono.grubentry=DEV/PART` (or `auto` for the real scan) writes the
// entry after the disks settle and logs "[grubentry] ok/failed: why".
void BootTest(const char* spec);
bool BootTestPending();
[[noreturn]] void BootTestEntry();

}  // namespace GrubEntry

// end of file.
