/* HomeLink-616 shim: esp_timer_get_time() = microseconds since boot (bflb_mtimer, port/hl_esp_port.c). */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int64_t esp_timer_get_time(void);

#ifdef __cplusplus
}
#endif
