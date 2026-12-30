//  kurono os - virtio-balloon host device
//
//  the guest's virtio_balloon driver reports 2 mb aligned runs of free pages through
//  a reporting queue; every lazy guest ram chunk wholly inside a run goes back to the
//  host and is faulted in again, zeroed, if the guest touches it later. when the host runs
//  short, Tick asks the guest for more (inflate) until there is room again.
#pragma once
#include <stdint.h>

namespace VBalloon {
    bool Init(uint8_t irq);
    void Tick();                   // once a second, vm lock held
    uint64_t ReleasedBytes();      // total handed back since the vm started
    uint64_t InflatedBytes();      // taken through the balloon since the vm started
    uint32_t TargetMb();
    uint32_t HeldMb();             // what the guest says is in the balloon now
    uint32_t Reports();
}

// end of file.
