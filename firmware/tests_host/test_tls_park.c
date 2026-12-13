/* Host test for the p7.6 TLS receive parking: compiles the REAL text of s_park / rx_park / bio_send / bio_recv
 * (extracted from port/hl_esp_tls.c by tools/test_tls_park.py into park_block.inc) against a scripted fake socket. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CONFIG_PSRAM 1
#define HL_TLS_RXPARK_BYTES 97
#define MM_FLAG_HEAP_PSRAM_0 0
#define MSG_DONTWAIT 8
#define MBEDTLS_ERR_SSL_WANT_READ (-0x6900)
#define MBEDTLS_ERR_SSL_WANT_WRITE (-0x6880)
#define MBEDTLS_ERR_NET_CONN_RESET (-0x0050)
#define MBEDTLS_ERR_NET_SEND_FAILED (-0x004E)
#define MBEDTLS_ERR_NET_RECV_FAILED (-0x004C)
struct hl_tls_park_stats { uint32_t on, cap, now, peak, bytes, calls, full, alloc_fail; };
struct esp_tls { int fd; int ssl_ready; uint8_t *park; size_t park_cap, park_head, park_len; int park_eof, park_err; };
static int g_alloc_fail;
static void *kmalloc(size_t n, int f) { (void)f; return g_alloc_fail ? NULL : malloc(n); }
/* fake socket: a byte stream `g_total` long, delivered in random pieces; EAGAIN when nothing is "arrived" */
static uint8_t g_stream[200000]; static size_t g_total, g_pos, g_arrived; static int g_eof_at_end, g_reset_at_end, g_send_block;
static unsigned g_seed = 12345; static unsigned rnd(void) { g_seed = g_seed * 1103515245u + 12345u; return (g_seed >> 8) & 0xffffff; }
static int lwip_recv(int fd, void *buf, size_t len, int flags) {
    (void)fd; (void)flags;
    if (g_pos == g_arrived) {
        if (g_pos == g_total && g_eof_at_end) return 0;
        if (g_pos == g_total && g_reset_at_end) { errno = ECONNRESET; return -1; }
        errno = EAGAIN; return -1;
    }
    size_t n = g_arrived - g_pos; if (n > len) n = len;
    size_t cut = 1 + rnd() % 40; if (n > cut) n = cut;
    memcpy(buf, g_stream + g_pos, n); g_pos += n; return (int)n;
}
static int lwip_send(int fd, const void *buf, size_t len, int flags) {
    (void)fd; (void)buf; (void)flags; if (g_send_block) { errno = EAGAIN; return -1; } return (int)len;
}
#include "park_block.inc"
static int bad;
#define CHK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void run(unsigned seed, size_t total, int eof, int reset) {
    struct esp_tls t; memset(&t, 0, sizeof(t)); t.fd = 3;
    g_seed = seed; g_total = total; g_pos = g_arrived = 0; g_eof_at_end = eof; g_reset_at_end = reset; g_alloc_fail = 0;
    for (size_t i = 0; i < total; i++) g_stream[i] = (uint8_t)(rnd() ^ (i * 7));
    static uint8_t out[200000]; size_t got = 0; int end = 0, guard = 0; uint8_t tmp[64];
    while (!end && guard++ < 5000000) {
        unsigned r = rnd() % 10;
        if (r < 3 && g_arrived < g_total) { g_arrived += 1 + rnd() % 60; if (g_arrived > g_total) g_arrived = g_total; }
        else if (r < 6) { g_send_block = 1; int s = bio_send(&t, tmp, 10); CHK(s == MBEDTLS_ERR_SSL_WANT_WRITE, "blocked send -> %d", s); g_send_block = 0; }
        else {
            int n = bio_recv(&t, tmp, 1 + rnd() % sizeof(tmp));
            if (n > 0) { memcpy(out + got, tmp, (size_t)n); got += (size_t)n; }
            else if (n == 0) { CHK(eof, "EOF without eof"); end = 1; }
            else if (n == MBEDTLS_ERR_NET_CONN_RESET) { CHK(reset, "reset without reset"); end = 1; }
            else { CHK(n == MBEDTLS_ERR_SSL_WANT_READ, "recv -> %d", n); if (!eof && !reset && got == total) end = 1; }
        }
        CHK(t.park_len <= HL_TLS_RXPARK_BYTES, "ring overfull %u", (unsigned)t.park_len);
    }
    CHK(end, "did not finish");
    CHK(got == total, "seed %u: got %u of %u bytes", seed, (unsigned)got, (unsigned)total);
    CHK(memcmp(out, g_stream, total) == 0, "seed %u: byte stream differs", seed);
    CHK(t.park_len == 0, "bytes left in ring");
    free(t.park);
}
int main(void) {
    for (unsigned s = 1; s <= 300; s++) run(s, 1000 + (s * 37) % 9000, 0, 0);
    for (unsigned s = 301; s <= 400; s++) run(s, 500 + s, 1, 0);
    for (unsigned s = 401; s <= 500; s++) run(s, 500 + s, 0, 1);
    CHK(s_park.full > 0, "ring never filled (test too weak)");
    CHK(s_park.peak == HL_TLS_RXPARK_BYTES, "peak %u", (unsigned)s_park.peak);
    /* switch off: a blocked send must not touch the socket */
    { struct esp_tls t; memset(&t, 0, sizeof(t)); g_total = 100; g_pos = 0; g_arrived = 100; g_eof_at_end = g_reset_at_end = 0;
      hl_tls_park_set(0); g_send_block = 1; uint8_t x[4]; bio_send(&t, x, 4); g_send_block = 0;
      CHK(g_pos == 0 && t.park == NULL, "park ran while off"); hl_tls_park_set(1); }
    /* no PSRAM block: old behaviour, data still readable from the socket */
    { struct esp_tls t; memset(&t, 0, sizeof(t)); g_total = 100; g_pos = 0; g_arrived = 100; g_alloc_fail = 1;
      g_send_block = 1; uint8_t x[64]; bio_send(&t, x, 4); g_send_block = 0;
      CHK(t.park == NULL && s_park.alloc_fail == 1, "alloc fail not counted");
      int n = bio_recv(&t, x, sizeof(x)); CHK(n > 0 && memcmp(x, g_stream, (size_t)n) == 0, "read after alloc fail -> %d", n); g_alloc_fail = 0; }
    printf("park calls=%u bytes=%u full=%u peak=%u\n", (unsigned)s_park.calls, (unsigned)s_park.bytes, (unsigned)s_park.full, (unsigned)s_park.peak);
    printf("TLS PARK HOST TEST: %s\n", bad ? "FAIL" : "PASS");
    return bad != 0;
}
