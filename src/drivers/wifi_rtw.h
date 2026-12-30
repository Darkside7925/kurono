#pragma once

#include "../kernel/types.h"

struct WifiDevice;   // fwd (drivers/wifi_dev.h)

namespace WifiRtw {

// firmware search directory on the Kurono fs. realtek ships per-chip blobs (for example
// rtw8821c_fw.bin and rtl8821cefw.bin), and a small list of conventional names is tried
// per chip.
#define WIFI_RTW_FW_DIR  "/system/lib/firmware/"

// probe for a realtek rtw nic and, if present, bring it up and register the
// radio with Ieee80211. returns false (does nothing) unless WifiDev::Present()
// and the family is WIFI_FAM_REALTEK_RTW. safe to call once at boot/net-init;
// idempotent (a second call after a successful register is a no-op).
bool TryRegister();

// true once TryRegister() has successfully registered the radio.
bool Registered();

} // namespace WifiRtw
// end of file.
