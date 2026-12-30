#pragma once
// the atheros/qualcomm WifiRadioOps driver for the software 802.11 mac. ath9k is on-die mac,
// firmware-free and implemented in full; ath10k is firmware-based and only a scaffold. register
// numbers and sequences are cited from linux ath9k and ath10k.

#include "../kernel/types.h"

namespace WifiAth {

// probe the device family, init the correct path (ath9k or ath10k), and register
// the radio with the 802.11 stack. returns false unless WifiDev::Present() and
// the family is ATH9K or ATH10K; otherwise brings the radio up and returns true.
// this is the single entry point the kernel/net layer calls to light up an
// atheros card.
bool TryRegister();

// true once TryRegister() succeeded and the ops are live.
bool IsActive();

}  // namespace WifiAth
// end of file.
