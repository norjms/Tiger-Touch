/* strlcpy and strlcat for C libraries without them (glibc before 2.38, as on
 * Raspberry Pi OS 12 "bookworm"). Built only when the C library lacks them. */
#include <string.h>

size_t strlcpy(char *dst, const char *src, size_t size)
{
    size_t n = strlen(src);
    if (size)
    {
        size_t c = n >= size ? size - 1 : n;
        memcpy(dst, src, c);
        dst[c] = 0;
    }
    return n;
}

size_t strlcat(char *dst, const char *src, size_t size)
{
    size_t d = strnlen(dst, size);
    if (d == size)
    {
        return size + strlen(src);
    }
    return d + strlcpy(dst + d, src, size - d);
}
