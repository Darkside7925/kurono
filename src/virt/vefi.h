//  kurono os - virtio-blk device for the installed Linux's own EFI copy
//  (virt/efi_disk.h). a second disk, /dev/vdb in the guest.
#pragma once
#include "../kernel/types.h"
namespace VEfi {
    bool Init(uint8_t irq, const char* id);
    bool Active();
}
// end of file.
