#pragma once
#include "../kernel/types.h"

// keeps a boot log on the usb stick kurono started from, inside the preallocated
// KURONO.LOG on that stick's partition. the file has 8 slots, one boot each.
namespace StickLog {
    // a usb disk with one KURONO partition and a contiguous KURONO.LOG in it.
    bool Open();
    // bring the slot up to date with everything logged so far.
    bool Save();
}

// end of file.
