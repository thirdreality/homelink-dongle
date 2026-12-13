/* HomeLink-616 HTTP(S) transport seam for port/hl_http_client.c.
 * Target: port/hl_http_bl.c (SDK https_wrapper: lwIP socket + mbedTLS, server verified against the firmware
 * cert bundle, SNI/hostname check = host). Host tests: a plain-socket fake (tests_host/fake_http_plat.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct hl_http_conn hl_http_conn_t;

/* NULL on DNS/TCP/TLS/verification failure. */
hl_http_conn_t *hl_http_plat_connect(const char *host, uint16_t port, bool tls, int timeout_ms);
/* bytes sent (== len) or -1. */
int hl_http_plat_send(hl_http_conn_t *c, const void *data, size_t len);
/* >0 bytes, 0 = peer closed, -1 = error, -2 = timeout. */
int hl_http_plat_recv(hl_http_conn_t *c, void *buf, size_t cap, int timeout_ms);
void hl_http_plat_close(hl_http_conn_t *c);
/* true when TLS server verification is available (target: cert bundle present). */
bool hl_http_plat_tls_ready(void);
