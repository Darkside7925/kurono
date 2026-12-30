#pragma once
// hands the running guest kurono's own kwl-proxy at every start, so an image built
// before the clipboard (or any later fix) gets it without a rebuild.
#include <stdint.h>

namespace GuestSync {
    void Start();      // once, when the first guest is started

    // the new way: append the proxy and a small hook to the guest's initramfs
    // before the vm starts (alpine and debian only).
    bool InitrdEnabled();
    bool BuildInitrd(const uint8_t* initrd, uint32_t initrd_size, const char* cmdline,
                     const uint8_t** new_initrd, uint32_t* new_size,
                     uint8_t** owned, uint32_t* owned_bytes,
                     char* cmdline_out, int cmdline_cap);
    void FreeInitrd(uint8_t* owned, uint32_t owned_bytes);
}
