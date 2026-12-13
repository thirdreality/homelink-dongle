/* HomeLink-616: hl_http_plat (HTTP transport for port/hl_http_client.c / upstream vm_api.c) on port/hl_esp_tls.c.
 * P5.3: replaces the SDK https_wrapper so the REST calls and the Noise session share ONE TLS client and the same
 * resilient connect (hl_net_connect: per-address timeout + public-DNS fallback). TLS always verifies the server
 * against the firmware certificate bundle; with no bundle, TLS is refused. Plain http:// uses hl_net_connect. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/sockets.h"
#include "bl_crt_bundle.h"
#include "esp_tls.h"
#include "hl_net.h"
#include "hl_http_plat.h"

struct hl_http_conn {
    esp_tls_t *tls; /* NULL for plain HTTP */
    int fd;
};

bool hl_http_plat_tls_ready(void) { return bl_crt_bundle_is_available() == 1; }

hl_http_conn_t *hl_http_plat_connect(const char *host, uint16_t port, bool tls, int timeout_ms) {
    if (!host || (tls && !hl_http_plat_tls_ready())) return NULL;
    if (timeout_ms <= 0) timeout_ms = 15000;
    hl_http_conn_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->fd = -1;
    if (tls) {
        c->tls = esp_tls_init();
        esp_tls_cfg_t cfg = { .crt_bundle_attach = NULL, .timeout_ms = timeout_ms };
        if (!c->tls || esp_tls_conn_new_sync(host, (int)strlen(host), port, &cfg, c->tls) != 1) {
            if (c->tls) esp_tls_conn_destroy(c->tls);
            free(c);
            return NULL;
        }
        esp_tls_get_conn_sockfd(c->tls, &c->fd);
    } else {
        c->fd = hl_net_connect(host, port, timeout_ms, NULL);
        if (c->fd < 0) {
            free(c);
            return NULL;
        }
    }
    return c;
}

int hl_http_plat_send(hl_http_conn_t *c, const void *data, size_t len) {
    if (!c) return -1;
    size_t done = 0;
    while (done < len) {
        int n = c->tls ? (int)esp_tls_conn_write(c->tls, (const uint8_t *)data + done, len - done)
                       : lwip_send(c->fd, (const uint8_t *)data + done, len - done, 0);
        if (n > 0) {
            done += (size_t)n;
        } else if (c->tls && (n == ESP_TLS_ERR_SSL_WANT_WRITE || n == ESP_TLS_ERR_SSL_WANT_READ)) {
            continue; /* blocking socket with SO_SNDTIMEO: mbedTLS retries */
        } else {
            return -1;
        }
    }
    return (int)len;
}

int hl_http_plat_recv(hl_http_conn_t *c, void *buf, size_t cap, int timeout_ms) {
    if (!c || !buf || !cap) return -1;
    for (;;) {
        if (!(c->tls && esp_tls_get_bytes_avail(c->tls) > 0)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(c->fd, &rfds);
            struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
            int s = lwip_select(c->fd + 1, &rfds, NULL, NULL, &tv);
            if (s == 0) return -2;
            if (s < 0) return -1;
        }
        int n = c->tls ? (int)esp_tls_conn_read(c->tls, buf, cap) : lwip_recv(c->fd, buf, cap, 0);
        if (n > 0) return n;
        if (n == 0) return 0;
        if (c->tls && (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE)) continue; /* partial record */
        return -1;
    }
}

void hl_http_plat_close(hl_http_conn_t *c) {
    if (!c) return;
    if (c->tls) esp_tls_conn_destroy(c->tls);
    else if (c->fd >= 0) lwip_close(c->fd);
    free(c);
}
