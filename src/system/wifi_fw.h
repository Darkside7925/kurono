
#pragma once

#include "../kernel/types.h"

namespace WiFiFw {

// true when this build carries the ISO's Wi-Fi firmware container
bool Carried();

// unpack the container into KVFS. idempotent (done once at boot); force unpacks
// again, which is how the self test exercises it. returns the file count.
int UnpackOnce(bool force = false);

// how many firmware files the last UnpackOnce wrote (0 = nothing carried)
uint16_t CarriedFiles();

// the carried bytes of one driver request name (<name> as request_firmware
// asks it, e.g. "iwlwifi-gl-c0-fm-c0-92.ucode", "mediatek/...bin"), or null
// when this build does not carry it. a heap buffer the caller frees. This is
// what LinuxGet::do_firmware serves before it goes to the network, so the ISO
// session needs no download for these.
uint8_t* Read(const char* name, uint32_t* len);

// this returns the firmware names the native wi-fi driver should ask for on a pci
// device, taken from the pinned table. 0 means no table.
int RequestNames(uint16_t vendor, uint16_t device, const char** out, int max);

// kurono.wififw.test=1: unpack and check every carried file against the pinned
// size + sha256 of src/system/lg_fw_table.h. logs "[wififw] SELF TEST PASS".
int BootSelfTest();

}  // namespace WiFiFw

// end of file.
