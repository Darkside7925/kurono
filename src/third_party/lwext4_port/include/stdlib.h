#pragma once
/* Minimal freestanding <stdlib.h> for the vendored lwext4 build.
 * lwext4 only needs qsort from here (ext4_dir_idx.c); its allocator is
 * redirected to ext4_user_* by CONFIG_USE_USER_MALLOC. */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void qsort(void* base, size_t nmemb, size_t size,
           int (*compar)(const void*, const void*));

#ifdef __cplusplus
}
#endif
