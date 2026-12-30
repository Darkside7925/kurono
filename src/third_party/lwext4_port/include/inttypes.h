#pragma once
/* Minimal freestanding <inttypes.h> for the vendored lwext4 build.
 * Only the printf format macros are used, and only by debug code. */
#include <stdint.h>

#ifndef PRIu64
#define PRIu64 "llu"
#endif
#ifndef PRId64
#define PRId64 "lld"
#endif
#ifndef PRIx64
#define PRIx64 "llx"
#endif
#ifndef PRIu32
#define PRIu32 "u"
#endif
#ifndef PRId32
#define PRId32 "d"
#endif
#ifndef PRIx32
#define PRIx32 "x"
#endif
