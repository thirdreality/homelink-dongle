/* HomeLink-616 ESP-IDF shim: reset reason + shutdown handlers. Sync 3 (093f5309) moved this file here from
 * port/include_bugreport/: upstream link_events.c, bug_report.c and reset_reason.h (noise_control.cpp) all include
 * esp_system.h now. esp_reset_reason() is implemented in port/hl_bug_report_port.c (PSRAM product build). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Same names and order as ESP-IDF esp_system.h (bug_report.c switches over all of them). */
typedef enum {
    ESP_RST_UNKNOWN,
    ESP_RST_POWERON,
    ESP_RST_EXT,
    ESP_RST_SW,
    ESP_RST_PANIC,
    ESP_RST_INT_WDT,
    ESP_RST_TASK_WDT,
    ESP_RST_WDT,
    ESP_RST_DEEPSLEEP,
    ESP_RST_BROWNOUT,
    ESP_RST_SDIO,
    ESP_RST_USB,
    ESP_RST_JTAG,
    ESP_RST_EFUSE,
    ESP_RST_PWR_GLITCH,
    ESP_RST_CPU_LOCKUP,
} esp_reset_reason_t;

esp_reset_reason_t esp_reset_reason(void);

/* SYNC 093f5309 (link_events.c): shutdown handlers, run by hl_run_shutdown_handlers() before a planned restart
 * (port/hl_sync_shims.c). ESP_ERR_INVALID_STATE when already registered, ESP_ERR_NO_MEM when full (as ESP-IDF). */
#include "esp_err.h"
typedef void (*shutdown_handler_t)(void);
esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler);
void hl_run_shutdown_handlers(void);

#ifdef __cplusplus
}
#endif
