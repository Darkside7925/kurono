// single definition point for the embedded wallpaper bitmaps. the generated wallpaper headers only
// declare the arrays, and this file defines each bitmap once. the headers must not hold `static const`
// arrays: each source file that included one would get its own multi-megabyte copy in rodata.
#define KURONO_WP_IMPL
#include "wallpaper.h"
#include "wallpaper2.h"

// end of file.
