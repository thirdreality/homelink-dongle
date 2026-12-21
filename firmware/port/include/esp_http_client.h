/* HomeLink-616 ESP-IDF shim: the esp_http_client subset upstream vm_api.c uses, implemented in
 * port/hl_http_client.c on a small transport seam (port/include/hl_http_plat.h; target = SDK https_wrapper +
 * mbedTLS + firmware cert bundle). Semantics follow ESP-IDF where vm_api.c depends on them:
 *  - perform() returns ESP_OK once a status line was received (any status), ESP_FAIL on transport errors;
 *  - body bytes arrive as HTTP_EVENT_ON_DATA (de-chunked);
 *  - with disable_auto_redirect, a 3xx raises HTTP_EVENT_REDIRECT; if the handler calls
 *    esp_http_client_set_redirection() the request is re-sent to Location inside the same perform() (max 3);
 *  - get_url() returns scheme://host:port/path (numeric port), which vm_api's same-origin check relies on. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HTTP_METHOD_GET = 0,
    HTTP_METHOD_POST = 1,
} esp_http_client_method_t;

typedef enum {
    HTTP_EVENT_ERROR = 0,
    HTTP_EVENT_ON_CONNECTED = 1,
    HTTP_EVENT_HEADERS_SENT = 2,
    HTTP_EVENT_ON_HEADER = 3,
    HTTP_EVENT_ON_DATA = 4,
    HTTP_EVENT_ON_FINISH = 5,
    HTTP_EVENT_DISCONNECTED = 6,
    HTTP_EVENT_REDIRECT = 7,
    HTTP_EVENT_ON_STATUS_CODE = 8, /* SYNC 093f5309: raised once the status line is read (vm_api.c) */
} esp_http_client_event_id_t;

typedef struct hl_http_client *esp_http_client_handle_t;

typedef struct {
    esp_http_client_event_id_t event_id;
    esp_http_client_handle_t client;
    void *data;
    int data_len;
    void *user_data;
    char *header_key;
    char *header_value;
} esp_http_client_event_t;

typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t *evt);

typedef struct {
    const char *url;
    esp_http_client_method_t method;
    int timeout_ms;
    int buffer_size;
    int buffer_size_tx;
    http_event_handle_cb event_handler;
    void *user_data;
    esp_err_t (*crt_bundle_attach)(void *conf);
    bool disable_auto_redirect;
    int max_redirection_count; /* SYNC 093f5309: limit for redirects followed inside perform(); 0 = default 3 */
} esp_http_client_config_t;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t client, const char *key, const char *value);
esp_err_t esp_http_client_delete_header(esp_http_client_handle_t client, const char *key);
esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t client, const char *data, int len);
esp_err_t esp_http_client_perform(esp_http_client_handle_t client);
int esp_http_client_get_status_code(esp_http_client_handle_t client);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client);
esp_err_t esp_http_client_get_url(esp_http_client_handle_t client, char *url, int len);
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t client);

#ifdef __cplusplus
}
#endif
