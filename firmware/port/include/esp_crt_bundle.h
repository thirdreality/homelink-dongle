/* HomeLink-616 ESP-IDF shim: certificate bundle. HTTPS in port/hl_http_client.c always verifies the server
 * against the SDK firmware bundle (CONFIG_X509_CERTIFICATE_BUNDLE) and refuses to connect when the bundle is
 * missing; this symbol only exists so upstream `.crt_bundle_attach = esp_crt_bundle_attach` compiles. */
#pragma once
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t esp_crt_bundle_attach(void *conf);

#ifdef __cplusplus
}
#endif
