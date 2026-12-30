// driver_set: the KLD driver containers carried by the setup kernel (DRVSET.TAR, linked only into
// kurono.elf). The tar is a plain ustar of objcopy --strip-debug'd containers named by their root 8.3
// names (KLDE1K.ELF). The At call returns the 11 byte, space padded 8.3 name that KAsset and DiskLog
// use, plus a pointer into the tar itself, with no copies.
#pragma once

#include "../kernel/types.h"

namespace DriverSet {

int Count();
bool At(int i, char name83[12], const uint8_t** data, uint32_t* len);
// null unless the tar is valid and has name (family name or 8.3 name)
const uint8_t* Find(const char* name, uint32_t* len);

}  // namespace DriverSet

// end of file.
