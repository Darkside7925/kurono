#pragma once
/* Minimal freestanding <stdio.h> for the vendored lwext4 build.
 * CONFIG_DEBUG_PRINTF is turned off in the kernel, so these are only
 * declared for completeness; enabling lwext4 debug output needs a printf
 * implementation that writes to the kernel serial log. */
#include <stddef.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

int printf(const char* fmt, ...);
int snprintf(char* buf, size_t n, const char* fmt, ...);
int vsnprintf(char* buf, size_t n, const char* fmt, va_list ap);

#ifdef __cplusplus
}
#endif
