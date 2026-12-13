/* Host fake for hl_http_plat: plain TCP sockets (TLS requests are sent in clear to the local test server). */
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hl_http_plat.h"

struct hl_http_conn { int fd; };
int fake_tls_ready = 1;
int fake_connects;

bool hl_http_plat_tls_ready(void) { return fake_tls_ready; }

hl_http_conn_t *hl_http_plat_connect(const char *host, uint16_t port, bool tls, int timeout_ms) {
    (void)tls; (void)timeout_ms;
    fake_connects++;
    const char *real = getenv("FAKE_HTTP_PORT");
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(real ? (uint16_t)atoi(real) : port) };
    (void)host;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { if (fd >= 0) close(fd); return NULL; }
    hl_http_conn_t *c = malloc(sizeof *c);
    c->fd = fd;
    return c;
}
int hl_http_plat_send(hl_http_conn_t *c, const void *d, size_t n) {
    size_t done = 0;
    while (done < n) { ssize_t k = send(c->fd, (const char *)d + done, n - done, 0); if (k <= 0) return -1; done += (size_t)k; }
    return (int)n;
}
int hl_http_plat_recv(hl_http_conn_t *c, void *b, size_t cap, int timeout_ms) {
    struct pollfd p = { .fd = c->fd, .events = POLLIN };
    int r = poll(&p, 1, timeout_ms);
    if (r == 0) return -2;
    if (r < 0) return -1;
    ssize_t k = recv(c->fd, b, cap > 7 ? 7 : cap, 0); /* tiny reads: exercise line/chunk reassembly */
    return k < 0 ? -1 : (int)k;
}
void hl_http_plat_close(hl_http_conn_t *c) { if (c) { close(c->fd); free(c); } }

/* vm_api.c retry backoff: no real sleeping in host tests */
#include <stdint.h>
int fake_delays;
void vTaskDelay(uint32_t ticks) { (void)ticks; fake_delays++; }
