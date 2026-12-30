#pragma once
#include "types.h"

// kmemx self-test harness, run at boot with kurono.kmemxtest, logged to serial. stage 1 is an lz4
// roundtrip over 1000 synthetic 4 kb pages of mixed content, crc32 checked both ways.

namespace KMemXTest {

//  run every registered self-test; log "KMEMX-TEST: <name> PASS|FAIL ..." lines
//  and a final "KMEMX-TEST: SUMMARY <pass>/<total>" to serial. returns the pass
//  count. safe to call once the heap + pmm are up.
int RunAll();

}  // namespace KMemXTest

// end of file.
