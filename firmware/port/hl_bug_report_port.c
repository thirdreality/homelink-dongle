/* HomeLink-616 upstream sync (14aa2e13), stage 2: what upstream muse/bug_report.c (byte-identical) needs from the
 * platform. Headers: port/include_bugreport/ (seen by bug_report.c and this file only).
 * Nothing here has run on a board. Functions marked SYNC-STUB return a fixed value and are listed in SYNC_NOTES.md. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <FreeRTOS.h>
#include <task.h>

#include "esp_err.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "hl_heap_guard.h"
#include "hl_wifi_plat.h"

/* SYNC-STUB: always "unknown". The SDK has bl_sys_rstinfo_get() (drivers/sys/bl616cl), but nothing in this
 * board's start-up calls bl_sys_rstinfo_init(), which reads and CLEARS the HBN reset event and rewrites the
 * retained reason word; whether that is safe/meaningful here has to be tried on a board before it is wired up. */
esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_UNKNOWN; }

/* SYNC-STUB x3: no OTA on this port (port/hl_ota_stub.c), so no running/boot partition or image state to report;
 * bug_report.c prints "unknown" for all three. */
const esp_partition_t *esp_ota_get_running_partition(void) { return NULL; }
const esp_partition_t *esp_ota_get_boot_partition(void) { return NULL; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *ota_state) {
    (void)partition;
    (void)ota_state;
    return ESP_FAIL;
}

/* Real: RSSI/BSSID/channel of the associated AP from the Wi-Fi driver (task context: the bug_report task). */
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info) {
    if (!ap_info) return ESP_FAIL;
    memset(ap_info, 0, sizeof(*ap_info));
    return hl_wifi_plat_get_ap(ap_info->bssid, &ap_info->rssi, &ap_info->primary) ? ESP_OK : ESP_FAIL;
}

/* bug_report.c's xTaskCreate (see hl_bug_report_port.h). The stack (12288 B, upstream's value) is internal RAM:
 * FreeRTOS stacks come from OCRAM (then WRAM) on this port, there is no static slot for this task.
 * bug.report is a remote command, and hl_task_create_guarded() resets the device after 3 refusals spread over
 * 2 minutes (its policy for product tasks that must run). A report that cannot start must not count towards that:
 * ask first (hl_task_can_start() has no side effect) and answer "worker is unavailable" (upstream's
 * BUG_REPORT_START_TASK_UNAVAILABLE path) when the stack does not fit right now. Only a race between the check
 * and the create can still reach the guard's refusal count. */
BaseType_t hl_bug_report_task_create(TaskFunction_t fn, const char *name, size_t stack_bytes, void *arg,
                                     UBaseType_t prio, TaskHandle_t *handle) {
    if (!hl_task_can_start(name, stack_bytes, NULL)) return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    return hl_task_create_guarded(fn, name, stack_bytes, arg, prio, handle);
}
