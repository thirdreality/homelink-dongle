/* HomeLink-616 ESP-IDF shim: NVS init -> lfs_kv_init (mounts the "PSM" LittleFS partition, formats if empty). */
#pragma once
#include "nvs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVS_DEFAULT_PART_NAME "nvs"

esp_err_t nvs_flash_init(void);
esp_err_t nvs_flash_init_partition(const char *partition_label);

#ifdef __cplusplus
}
#endif
