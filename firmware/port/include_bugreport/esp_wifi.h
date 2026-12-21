/* HomeLink-616 ESP-IDF shim for muse/bug_report.c only: the associated AP's RSSI (the one field it reads).
 * Implemented in port/hl_bug_report_port.c on hl_wifi_plat_get_ap(). */
#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t bssid[6];
    uint8_t primary;
    int8_t rssi;
} wifi_ap_record_t;

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info);

#ifdef __cplusplus
}
#endif
