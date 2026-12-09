#pragma once
#include <stdint.h>
#include <stddef.h>
#define ESP_ROM_MD5_DIGEST_LEN 16
typedef struct
{
    uint64_t opaque[16];
} md5_context_t;
void esp_rom_md5_init(md5_context_t *ctx);
void esp_rom_md5_update(md5_context_t *ctx, const void *data, uint32_t len);
void esp_rom_md5_final(uint8_t *digest, md5_context_t *ctx);
