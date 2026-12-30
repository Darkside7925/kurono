// a small nvme controller for a kurono guest: enough nvme 1.4 for its polling driver, with an
// admin queue, up to 16 io queue pairs, read, write, flush, write zeroes. it sits on virtual
// pci bus and serves the workshop's throwaway disk.
#pragma once
#include "../kernel/types.h"

namespace VNvme {
    bool Init();        // vm creation, WorkDisk is open: register on the virtual pci bus
    void Reset();       // the vm is gone
    // the vcpu's own turn after a doorbell, with no lock held: move the data
    void Inline();
    void Stats(uint32_t* reads, uint32_t* writes, uint32_t* errors);
}

// end of file.
