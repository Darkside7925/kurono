#pragma once
// the disk write guard, as a setting. Off by default. When on, every nvme, sata and usb write outside
// the KURONO partition's files is refused (NVMe::SetWriteGuard and its windows, see nvme.h). With it
// off, Kurono still writes only inside its own partitions. Persist uses KURONO.KFS (the raw store at
// lba 0 is for qemu and blank disks only).
#include <stdint.h>

namespace DiskGuard {
    bool On();
    // 1 = kurono.diskguard=1, 0 = kurono.diskguard=0, -1 = the setting decides
    int BootLock();
    // on/off now and in ui.conf. false when a boot option locks it the other way.
    bool SetEnabled(bool on);
    // writes refused so far (outside the windows, plus the my-linux never-write table)
    uint64_t Refused();
    // other systems' partitions kept never-write (drivers/foreign_parts.h, the nvme disk); -1 when
    // kurono.foreignwrite=1 turned that off
    int OtherPartitions();
    // kernel only: read disk.guard from ui.conf once it is loaded
    void ApplySaved();
}
// end of file.
