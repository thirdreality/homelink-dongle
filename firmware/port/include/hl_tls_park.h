/* p7.6 (PSRAM builds): TLS receive parking. See port/hl_esp_tls.c. */
#pragma once
#include <stdint.h>

struct hl_tls_park_stats {
    uint32_t on;          /* 1 = parking enabled (default), 0 = old behaviour (hl_heap park 0) */
    uint32_t cap;         /* ring size in bytes (PSRAM), 0 until the first park */
    uint32_t now;         /* bytes parked right now */
    uint32_t peak;        /* most bytes parked at once since boot */
    uint32_t bytes;       /* total bytes moved through the ring since boot */
    uint32_t calls;       /* times a blocked TLS write drained the socket */
    uint32_t full;        /* times the ring was full (parking stopped, TCP flow control took over) */
    uint32_t alloc_fail;  /* PSRAM had no block for the ring: that connection runs without parking */
};

void hl_tls_park_get(struct hl_tls_park_stats *out);
void hl_tls_park_set(int on);
