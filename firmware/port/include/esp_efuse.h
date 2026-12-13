/* HomeLink-616 ESP-IDF shim: eFuse. BL616CL has no ESP HMAC-key eFuse; config_store only reads these when
 * CONFIG_NVS_ENCRYPTION is defined, which this port never defines (KV is plaintext, same as ESP builds without
 * flash encryption). Declarations exist so config_store.c compiles unchanged. */
#pragma once
#include <stdbool.h>
#include "esp_err.h"

typedef int esp_efuse_block_t;
typedef int esp_efuse_purpose_t;
#define EFUSE_BLK_KEY0 4
#define ESP_EFUSE_KEY_PURPOSE_HMAC_UP 8
