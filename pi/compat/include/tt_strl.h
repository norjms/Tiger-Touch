#pragma once
/* Given to every file with -include when the C library has no strlcpy. */
#include <stddef.h>
size_t strlcpy(char *dst, const char *src, size_t size);
size_t strlcat(char *dst, const char *src, size_t size);
