#pragma once
#include <string.h>
static inline long strscpy(char *dst, const char *src, size_t n)
{
	if (!n) return 0;
	size_t i = 0;
	for (; i + 1 < n && src[i]; i++) dst[i] = src[i];
	dst[i] = 0;
	return (long)i;
}
