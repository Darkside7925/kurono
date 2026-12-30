#pragma once
/* Forced include for every vendored lwext4 .c file (see the Makefile):
 * CONFIG_USE_USER_MALLOC renames ext4_malloc/calloc/realloc/free to
 * ext4_user_* but lwext4 ships no prototypes for them. Without these the C
 * compiler assumes an int return and truncates 64-bit pointers. */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void* ext4_user_malloc(size_t size);
void* ext4_user_calloc(size_t count, size_t size);
void* ext4_user_realloc(void* ptr, size_t size);
void  ext4_user_free(void* ptr);

#ifdef __cplusplus
}
#endif
