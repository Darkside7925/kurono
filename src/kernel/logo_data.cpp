// kurono os, the single definition point for the embedded logo bitmap.
//
// logo.h declares the 300x300 array. This file holds its one definition, so the kernel, the panic
// screen and the desktop share one copy of the 351 kb bitmap.
#define KURONO_LOGO_IMPL
#include "../../logo.h"

// end of file.
