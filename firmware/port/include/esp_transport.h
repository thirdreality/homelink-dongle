/* HomeLink-616 ESP-IDF shim (upstream sync 14aa2e13): the esp_transport handle type that network_proxy_tls.h and
 * vm_api.c name. No transport objects exist on this port: network_proxy_http_transport() returns NULL (proxy not
 * supported), so esp_transport_destroy() is never reached with a live handle (port/hl_sync_shims.c). */
#pragma once
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct esp_transport_item_t *esp_transport_handle_t;
esp_err_t esp_transport_destroy(esp_transport_handle_t t);

#ifdef __cplusplus
}
#endif
