
#pragma once

#include "types.h"

namespace KldFw {

// if a path under /system/lib/firmware is missing from KVFS, this tries the KURONO
// partition store. false means a path escape and the lookup must fail.
bool EnsureFile(const char* kurono_path, uint64_t address_space,
                const char* exe_path);

// the same, for a natively driven device (no container): the caller names the
// store family itself, e.g. "iwlwifi". what src/drivers/wifi_iwl.cpp uses on an
// installed system, where the setup's copy lives in FIRMWARE/IWLWIFI/ and no
// embedded container was linked.
bool EnsureFileFamily(const char* kurono_path, const char* family);

// load a file before the container asks for it, without holding the kernel lock during the
// read. for big files, from a kernel process. false: the container's own request tries again.
bool Preload(const char* family, const char* name);

// is this file in the store? loads nothing.
bool Has(const char* family, const char* name);

// the store on the partition changed (the linux setup wrote firmware): drop
// our read-only fat32 mount and its caches, the next miss mounts again.
void StoreChanged();

// diagnostics for the shell/status (optional).
uint32_t Served();
uint32_t Misses();
uint32_t Refused();

}  // namespace KldFw

// end of file.
