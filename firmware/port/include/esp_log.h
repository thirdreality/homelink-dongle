/* HomeLink-616 ESP-IDF shim: ESP_LOGx -> esp_log_write -> current vprintf sink (diagnostic_log hooks it).
 * Format matches ESP-IDF "L (ms) tag: msg" so diagnostic_log's tag filter ("link.") still works. */
#pragma once
#include <stdarg.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ESP_LOG_NONE = 0,
    ESP_LOG_ERROR,
    ESP_LOG_WARN,
    ESP_LOG_INFO,
    ESP_LOG_DEBUG,
    ESP_LOG_VERBOSE,
} esp_log_level_t;

#ifndef HL_LOG_LEVEL
#define HL_LOG_LEVEL ESP_LOG_INFO
#endif

uint32_t esp_log_timestamp(void);
void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

#define HL_LOG_(lvl, letter, tag, fmt, ...)                                                   \
    do {                                                                                       \
        if ((lvl) <= HL_LOG_LEVEL)                                                             \
            esp_log_write((lvl), (tag), letter " (%u) %s: " fmt "\r\n", (unsigned)esp_log_timestamp(), \
                          (tag), ##__VA_ARGS__);                                               \
    } while (0)

#define ESP_LOGE(tag, fmt, ...) HL_LOG_(ESP_LOG_ERROR, "E", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) HL_LOG_(ESP_LOG_WARN, "W", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) HL_LOG_(ESP_LOG_INFO, "I", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) HL_LOG_(ESP_LOG_DEBUG, "D", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGV(tag, fmt, ...) HL_LOG_(ESP_LOG_VERBOSE, "V", tag, fmt, ##__VA_ARGS__)

#ifdef __cplusplus
}
#endif
