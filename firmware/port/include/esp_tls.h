/* HomeLink-616 ESP-IDF shim: the esp_tls subset upstream noise_control.cpp uses, implemented in port/hl_esp_tls.c
 * directly on mbedTLS 3.6 + lwIP (not on the SDK https_wrapper: its BIO turns a non-blocking send's EAGAIN into
 * a fatal error, and upstream switches the socket to O_NONBLOCK for its event loop).
 * Server certificates are ALWAYS verified against the firmware bundle (CONFIG_X509_CERTIFICATE_BUNDLE); with no
 * bundle the connection is refused. cfg.crt_bundle_attach is accepted for source compatibility only. */
#pragma once
#include <stddef.h>
#include <sys/types.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Same values as MBEDTLS_ERR_SSL_WANT_READ / _WANT_WRITE (what ESP-IDF returns too). */
#define ESP_TLS_ERR_SSL_WANT_READ  (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)

typedef struct esp_tls esp_tls_t;

typedef struct {
    esp_err_t (*crt_bundle_attach)(void *conf);
    int timeout_ms; /* TCP connect timeout and SO_RCVTIMEO/SO_SNDTIMEO while the socket is blocking */
} esp_tls_cfg_t;

esp_tls_t *esp_tls_init(void);
/* 1 = connected (TCP + TLS handshake + certificate verified), -1 = failed. */
int esp_tls_conn_new_sync(const char *hostname, int hostlen, int port, const esp_tls_cfg_t *cfg, esp_tls_t *tls);
ssize_t esp_tls_conn_write(esp_tls_t *tls, const void *data, size_t datalen);
ssize_t esp_tls_conn_read(esp_tls_t *tls, void *data, size_t datalen);
ssize_t esp_tls_get_bytes_avail(esp_tls_t *tls);
esp_err_t esp_tls_get_conn_sockfd(esp_tls_t *tls, int *sockfd);
int esp_tls_conn_destroy(esp_tls_t *tls);

#ifdef __cplusplus
}
#endif
