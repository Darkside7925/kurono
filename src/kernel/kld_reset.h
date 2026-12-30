// kld_reset: reset a device between a killed driver and its next start.
#pragma once
#include "types.h"

namespace KldReset {

// reset the device family owns (PCI function level reset, usb port reset, the
// i2c pad's controller). how receives words saying what was done. false when no
// reset method worked (how says why).
bool Device(const char* family, uint32_t bdf, char* how, int cap, uint32_t wait_ms = 2000);

}  // namespace KldReset
// end of file.
