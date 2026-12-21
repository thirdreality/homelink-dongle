/* HomeLink-616 ESP-IDF shim: ESP-IDF spells FreeRTOS headers "freertos/X.h". */
#pragma once
#include <task.h>  /* angle brackets: a quoted include would find this file itself */

/* SYNC 093f5309: ESP-IDF additions that upstream log_tee.c / link_events.c call. Implemented in
 * port/hl_sync_shims.c (target build); host tests that link those files provide their own. */
#ifdef __cplusplus
extern "C" {
#endif
BaseType_t xPortCanYield(void);
unsigned char *xTaskGetStackStart(TaskHandle_t task);
#ifdef __cplusplus
}
#endif
