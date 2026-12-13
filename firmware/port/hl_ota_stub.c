/* HomeLink-616: ota.h for upstream noise_control.cpp until OTA lands (P7). Disabled -> link.register does not
 * advertise device.ota; a stray device.ota invoke is answered "skipped". */
#include <stddef.h>
#include "ota.h"
bool ota_is_enabled(void) { return false; }
void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    (void)url;
    (void)force;
    if (cb) {
        ota_event_t ev = { OTA_RESULT_SKIPPED, "OTA not supported on this build", NULL, "homelink616" };
        cb(&ev, user);
    }
}
