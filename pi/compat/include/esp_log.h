#pragma once
#include <stdint.h>
#include "esp_err.h"
#include "esp_system.h" /* as on ESP-IDF, where the log header brings it in */

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    ESP_LOG_NONE,
    ESP_LOG_ERROR,
    ESP_LOG_WARN,
    ESP_LOG_INFO,
    ESP_LOG_DEBUG,
    ESP_LOG_VERBOSE
} esp_log_level_t;

void tt_log(esp_log_level_t level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void esp_log_level_set(const char *tag, esp_log_level_t level);

#define ESP_LOGE(tag, ...) tt_log(ESP_LOG_ERROR, tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) tt_log(ESP_LOG_WARN, tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) tt_log(ESP_LOG_INFO, tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) tt_log(ESP_LOG_DEBUG, tag, __VA_ARGS__)
#define ESP_LOGV(tag, ...) tt_log(ESP_LOG_VERBOSE, tag, __VA_ARGS__)
#define ESP_EARLY_LOGI ESP_LOGI
#define ESP_EARLY_LOGW ESP_LOGW
#define ESP_EARLY_LOGE ESP_LOGE
#define ESP_LOG_BUFFER_HEX(tag, buf, len) ((void)(tag), (void)(buf), (void)(len))
#define ESP_LOG_BUFFER_HEXDUMP(tag, buf, len, lvl) ((void)(tag), (void)(buf), (void)(len))

#ifdef __cplusplus
}
#endif
