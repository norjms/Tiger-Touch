#pragma once
/* One kind of memory on Linux: every capability is plain malloc. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define MALLOC_CAP_EXEC (1 << 0)
#define MALLOC_CAP_32BIT (1 << 1)
#define MALLOC_CAP_8BIT (1 << 2)
#define MALLOC_CAP_DMA (1 << 3)
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_INTERNAL (1 << 11)
#define MALLOC_CAP_DEFAULT (1 << 12)

#define heap_caps_malloc(n, caps) ((void)(caps), malloc(n))
#define heap_caps_calloc(n, s, caps) ((void)(caps), calloc(n, s))
#define heap_caps_realloc(p, n, caps) ((void)(caps), realloc(p, n))
#define heap_caps_free(p) free(p)
#define heap_caps_aligned_alloc(a, n, caps) ((void)(caps), aligned_alloc(a, n))
/* Plenty, as far as the RAM guards are concerned. */
#define heap_caps_get_free_size(caps) ((void)(caps), (size_t)(64u * 1024u * 1024u))
#define heap_caps_get_largest_free_block(caps) ((void)(caps), (size_t)(16u * 1024u * 1024u))
#define heap_caps_get_minimum_free_size(caps) ((void)(caps), (size_t)(64u * 1024u * 1024u))
#define heap_caps_get_total_size(caps) ((void)(caps), (size_t)(1024u * 1024u * 1024u))
#define esp_get_free_heap_size() ((uint32_t)(64u * 1024u * 1024u))
#define esp_get_minimum_free_heap_size() ((uint32_t)(64u * 1024u * 1024u))
