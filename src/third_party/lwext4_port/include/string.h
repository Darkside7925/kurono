#pragma once
/* Minimal freestanding <string.h> for the vendored lwext4 build.
 * The kernel already provides memcpy/memset/memcmp/memmove/strlen in
 * kernel/types.cpp; the remaining routines are defined in
 * third_party/lwext4_port/lwext4_port.cpp. */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void*  memcpy(void* dst, const void* src, size_t n);
void*  memmove(void* dst, const void* src, size_t n);
void*  memset(void* dst, int v, size_t n);
int    memcmp(const void* a, const void* b, size_t n);
size_t strlen(const char* s);
int    strcmp(const char* a, const char* b);
int    strncmp(const char* a, const char* b, size_t n);
char*  strcpy(char* dst, const char* src);
char*  strncpy(char* dst, const char* src, size_t n);

#ifdef __cplusplus
}
#endif
