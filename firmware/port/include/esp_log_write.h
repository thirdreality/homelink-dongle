/* HomeLink-616 ESP-IDF shim: swappable vprintf sink used by ESP_LOGx (diagnostic_log installs its capture here). */
#pragma once
#include <stdarg.h>
#include "esp_log.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*vprintf_like_t)(const char *, va_list);

/* Returns the previous sink. Never NULL. */
vprintf_like_t esp_log_set_vprintf(vprintf_like_t func);

#ifdef __cplusplus
}
#endif
