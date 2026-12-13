/* HomeLink-616: resilient cloud TCP connect (see port/include/hl_net.h).
 * Built for target against lwIP (SDK headers) and for host tests against POSIX via a tiny lwip/ shim
 * (tests_host/net_shim/), with -DHL_PORT_HOST. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "hl_dns.h"
#include "hl_net.h"

#ifndef HL_PORT_HOST
#include "FreeRTOS.h"
#include "task.h"
#define NET_NOW_MS() ((int64_t)xTaskGetTickCount() * portTICK_PERIOD_MS)
#define CACHE_LOCK() taskENTER_CRITICAL()
#define CACHE_UNLOCK() taskEXIT_CRITICAL()
#else
#include <time.h>
static int64_t host_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#define NET_NOW_MS() host_now_ms()
#define CACHE_LOCK() ((void)0)
#define CACHE_UNLOCK() ((void)0)
#endif

#define PER_ADDR_CONNECT_MS 6000 /* one dead address must not eat the whole budget */
#define DNS_QUERY_MS 1500
#define MAX_CANDIDATES 12

#ifndef HL_PORT_HOST
static const char *const k_public_dns[] = { "8.8.8.8", "223.5.5.5", "1.1.1.1" };
#define DNS_PORT 53
#else
/* Host tests point the fallback at a local fake resolver (tests_host/test_net_p53.py). */
static const char *const k_public_dns[] = { "127.0.0.1", "127.0.0.1", "127.0.0.1" };
extern int hl_test_dns_port;
#define DNS_PORT hl_test_dns_port
#endif

/* ---- last-good-address cache ---- */
#define CACHE_N 4
static struct {
    char host[64];
    uint32_t ip;
} s_cache[CACHE_N];
static unsigned s_cache_next;

static uint32_t cache_get(const char *host) {
    uint32_t ip = 0;
    CACHE_LOCK();
    for (int i = 0; i < CACHE_N; i++) {
        if (s_cache[i].ip && !strcmp(s_cache[i].host, host)) ip = s_cache[i].ip;
    }
    CACHE_UNLOCK();
    return ip;
}

static void cache_put(const char *host, uint32_t ip) {
    if (strlen(host) >= sizeof(s_cache[0].host)) return;
    CACHE_LOCK();
    int slot = -1;
    for (int i = 0; i < CACHE_N; i++) {
        if (!strcmp(s_cache[i].host, host)) slot = i;
    }
    if (slot < 0) slot = (int)(s_cache_next++ % CACHE_N);
    strcpy(s_cache[slot].host, host);
    s_cache[slot].ip = ip;
    CACHE_UNLOCK();
}

static void cache_drop(const char *host, uint32_t ip) {
    CACHE_LOCK();
    for (int i = 0; i < CACHE_N; i++) {
        if (s_cache[i].ip == ip && !strcmp(s_cache[i].host, host)) s_cache[i].ip = 0;
    }
    CACHE_UNLOCK();
}

/* ---- resolvers ---- */
static int system_resolve(const char *host, uint32_t *ip) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (lwip_getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    *ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    lwip_freeaddrinfo(res);
    return 0;
}

static int public_resolve(const char *server, const char *host, uint32_t *ips, int max) {
    uint8_t q[300], r[512];
    static uint16_t s_id = 0x4c48;
    uint16_t id = ++s_id;
    int ql = hl_dns_build_query(q, sizeof(q), id, host);
    if (ql < 0) return -1;
    int fd = lwip_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = DNS_QUERY_MS / 1000, .tv_usec = (DNS_QUERY_MS % 1000) * 1000 };
    lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)DNS_PORT);
    inet_aton(server, &to.sin_addr);
    int n = -1;
    if (lwip_sendto(fd, q, (size_t)ql, 0, (struct sockaddr *)&to, sizeof(to)) == ql) {
        int64_t end = NET_NOW_MS() + DNS_QUERY_MS;
        while (NET_NOW_MS() < end) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int k = lwip_recvfrom(fd, r, sizeof(r), 0, (struct sockaddr *)&from, &fl);
            if (k <= 0) break;
            if (from.sin_addr.s_addr != to.sin_addr.s_addr || from.sin_port != to.sin_port) continue;
            n = hl_dns_parse_a(r, (size_t)k, id, ips, max);
            if (n >= 0) break; /* a stray/garbled datagram: keep waiting */
        }
    }
    lwip_close(fd);
    return n;
}

/* ---- connect one address with a bounded timeout ---- */
static int connect_ip(uint32_t ip, int port, int timeout_ms) {
    int fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = ip;
    int fl = lwip_fcntl(fd, F_GETFL, 0);
    lwip_fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = lwip_connect(fd, (struct sockaddr *)&a, sizeof(a));
    if (rc != 0 && errno != EINPROGRESS) goto fail;
    if (rc != 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
        if (lwip_select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) goto fail;
        int err = 0;
        socklen_t el = sizeof(err);
        if (lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) goto fail;
    }
    lwip_fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    return fd;
fail:
    lwip_close(fd);
    return -1;
}

static const char *ipstr(uint32_t ip, char *buf) {
    struct in_addr a;
    a.s_addr = ip;
    snprintf(buf, 16, "%s", inet_ntoa(a));
    return buf;
}

typedef struct {
    uint32_t ip[MAX_CANDIDATES];
    const char *src[MAX_CANDIDATES];
    int n;
} cands_t;

static void add_cand(cands_t *c, uint32_t ip, const char *src) {
    if (!ip) return;
    for (int i = 0; i < c->n; i++) {
        if (c->ip[i] == ip) return;
    }
    if (c->n < MAX_CANDIDATES) {
        c->ip[c->n] = ip;
        c->src[c->n] = src;
        c->n++;
    }
}

static void add_public(cands_t *c, const char *host, int server_idx) {
    uint32_t ips[4];
    int k = public_resolve(k_public_dns[server_idx], host, ips, 4);
    for (int i = 0; i < k; i++) add_cand(c, ips[i], k_public_dns[server_idx]);
}

int hl_net_connect(const char *host, int port, int timeout_ms, char *ip_out) {
    if (!host || !*host || timeout_ms <= 0) return -1;
    int64_t deadline = NET_NOW_MS() + timeout_ms;
    cands_t c = { .n = 0 };
    struct in_addr lit;
    if (inet_aton(host, &lit)) {
        add_cand(&c, lit.s_addr, "literal");
    } else {
        add_cand(&c, cache_get(host), "cache");
        uint32_t ip = 0;
        if (system_resolve(host, &ip) == 0) add_cand(&c, ip, "system");
    }
    int tried = 0, next_public = 0;
    char b[16];
    for (;;) {
        while (tried < c.n) {
            int left = (int)(deadline - NET_NOW_MS());
            if (left <= 0) goto out_of_time;
            int per = left < PER_ADDR_CONNECT_MS ? left : PER_ADDR_CONNECT_MS;
            uint32_t ip = c.ip[tried];
            const char *src = c.src[tried];
            tried++;
            int fd = connect_ip(ip, port, per);
            if (fd >= 0) {
                struct timeval to = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
                lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
                lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));
                int one = 1;
                lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                if (strcmp(src, "cache") && strcmp(src, "literal")) cache_put(host, ip);
                if (strcmp(src, "system") && strcmp(src, "cache") && strcmp(src, "literal"))
                    printf("[net] %s:%d via %s (DNS %s; system DNS answer did not connect)\r\n", host, port,
                           ipstr(ip, b), src);
                if (ip_out) ipstr(ip, ip_out);
                return fd;
            }
            printf("[net] %s:%d: %s (%s) did not connect\r\n", host, port, ipstr(ip, b), src);
            if (!strcmp(src, "cache")) cache_drop(host, ip);
        }
        if (inet_aton(host, &lit)) break;
        if (next_public >= (int)(sizeof(k_public_dns) / sizeof(k_public_dns[0]))) break;
        if (deadline - NET_NOW_MS() < 1000) goto out_of_time;
        add_public(&c, host, next_public++);
    }
    printf("[net] %s:%d: no address connected (%d tried)\r\n", host, port, tried);
    return -1;
out_of_time:
    printf("[net] %s:%d: timed out after %d address(es)\r\n", host, port, tried);
    return -1;
}

int hl_net_resolve_all(const char *host, unsigned *ips, const char **src, int max) {
    cands_t c = { .n = 0 };
    add_cand(&c, cache_get(host), "cache");
    uint32_t ip = 0;
    if (system_resolve(host, &ip) == 0) add_cand(&c, ip, "system");
    for (int s = 0; s < (int)(sizeof(k_public_dns) / sizeof(k_public_dns[0])); s++) add_public(&c, host, s);
    int n = c.n < max ? c.n : max;
    for (int i = 0; i < n; i++) {
        ips[i] = c.ip[i];
        if (src) src[i] = c.src[i];
    }
    return n;
}
