/* HomeLink-616: esp_tls (port/include/esp_tls.h) on mbedTLS 3.6 + lwIP sockets.
 * - TCP connect via hl_net_connect(): per-address timeout, falls back to public DNS when the DHCP DNS answer
 *   does not connect; then SO_RCVTIMEO/SO_SNDTIMEO = timeout.
 * - TLS 1.2 client, SNI + hostname verification = hostname, server verified against the firmware certificate
 *   bundle (bl_crt_bundle). No bundle -> refuse (never VERIFY_NONE).
 * - BIO maps EAGAIN/EWOULDBLOCK to WANT_READ/WANT_WRITE in both directions, so upstream's O_NONBLOCK event loop
 *   and its partial-write retry (same pointer, same length) work as on ESP-IDF.
 * Built without the ESP shims except esp_tls.h/esp_err.h (sees SDK mbedTLS/lwIP headers). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h" /* MBEDTLS_ERR_NET_* codes only; no net_sockets functions are used */
#include "bl_crt_bundle.h"
#include "esp_tls.h"
#include "hl_net.h"

struct esp_tls {
    int fd;
    int ssl_ready;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
#if defined(CONFIG_PSRAM)
    uint8_t *park;          /* PSRAM ring, allocated on the first blocked send of this connection */
    size_t park_cap, park_head, park_len;
    int park_eof, park_err; /* what the socket said while parking; replayed once the ring is empty */
#endif
};

/* p7.6 (PSRAM builds): receive parking.
 * Upstream's write_all() retries a blocked TLS write for up to 15 s and reads nothing meanwhile. Inbound TCP data
 * then waits inside lwIP, and every frame of 500 B or more (CONFIG_WL80211_RX_ZEROCOPY_THRES) keeps one of the Wi-Fi
 * driver's 26 receive buffers until the socket is read. Once they are all held, the driver cannot receive anything,
 * including the ACK the blocked write is waiting for: the write can only time out and the session is torn down.
 * So when a send returns EAGAIN, move whatever the socket holds into a PSRAM ring; bio_recv() serves the ring first.
 * mbedTLS sees the same byte stream in the same order. Single task per connection (the owner of the esp_tls), as
 * before. Ring full -> parking stops and TCP flow control applies as before. `hl_heap park 0` turns it off (test). */
#if defined(CONFIG_PSRAM)
#include "mm.h"
#include "hl_tls_park.h"
#ifndef HL_TLS_RXPARK_BYTES
#define HL_TLS_RXPARK_BYTES (256 * 1024)
#endif
/* Release default: OFF. The p7.6 load runs showed no benefit from parking (driver RX buffers were never short);
 * the code stays for diagnosis and can be switched on at run time with `hl_heap park 1`. */
#ifndef HL_TLS_PARK_DEFAULT
#define HL_TLS_PARK_DEFAULT 0
#endif
static struct hl_tls_park_stats s_park = { .on = HL_TLS_PARK_DEFAULT };

void hl_tls_park_get(struct hl_tls_park_stats *out) { *out = s_park; }
void hl_tls_park_set(int on) { s_park.on = on ? 1 : 0; }

static void rx_park(struct esp_tls *t) {
    if (!s_park.on || t->park_eof || t->park_err) return;
    if (t->park == NULL) {
        t->park = kmalloc(HL_TLS_RXPARK_BYTES, MM_FLAG_HEAP_PSRAM_0);
        if (t->park == NULL) { s_park.alloc_fail++; t->park_err = -1; return; }
        t->park_cap = HL_TLS_RXPARK_BYTES;
        t->park_head = t->park_len = 0;
        s_park.cap = (uint32_t)t->park_cap;
    }
    s_park.calls++;
    for (;;) {
        size_t space = t->park_cap - t->park_len;
        if (space == 0) { s_park.full++; break; }
        size_t tail = (t->park_head + t->park_len) % t->park_cap;
        size_t chunk = t->park_cap - tail;
        if (chunk > space) chunk = space;
        int n = lwip_recv(t->fd, t->park + tail, chunk, MSG_DONTWAIT);
        if (n > 0) {
            t->park_len += (size_t)n;
            s_park.bytes += (uint32_t)n;
            if (t->park_len > s_park.peak) s_park.peak = (uint32_t)t->park_len;
            continue;
        }
        if (n == 0) t->park_eof = 1;
        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) t->park_err = errno ? errno : EIO;
        break;
    }
    s_park.now = (uint32_t)t->park_len;
}
#endif

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    struct esp_tls *t = ctx;
    int n = lwip_send(t->fd, buf, len, 0);
    if (n >= 0) return n;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
#if defined(CONFIG_PSRAM)
        rx_park(t); /* may change errno; the result of the send is already decided */
#endif
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (errno == EPIPE || errno == ECONNRESET) return MBEDTLS_ERR_NET_CONN_RESET;
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    struct esp_tls *t = ctx;
#if defined(CONFIG_PSRAM)
    if (t->park_len > 0) {
        size_t n = t->park_cap - t->park_head; /* contiguous part; a short read is fine for a BIO */
        if (n > t->park_len) n = t->park_len;
        if (n > len) n = len;
        memcpy(buf, t->park + t->park_head, n);
        t->park_head = (t->park_head + n) % t->park_cap;
        t->park_len -= n;
        if (t->park_len == 0) t->park_head = 0;
        s_park.now = (uint32_t)t->park_len;
        return (int)n;
    }
    if (t->park_eof) return 0;
    if (t->park_err > 0)
        return (t->park_err == EPIPE || t->park_err == ECONNRESET) ? MBEDTLS_ERR_NET_CONN_RESET
                                                                   : MBEDTLS_ERR_NET_RECV_FAILED;
#endif
    int n = lwip_recv(t->fd, buf, len, 0);
    if (n >= 0) return n;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_READ;
    if (errno == EPIPE || errno == ECONNRESET) return MBEDTLS_ERR_NET_CONN_RESET;
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

esp_tls_t *esp_tls_init(void) {
    esp_tls_t *t = calloc(1, sizeof(*t));
    if (t) t->fd = -1;
    return t;
}

int esp_tls_conn_new_sync(const char *hostname, int hostlen, int port, const esp_tls_cfg_t *cfg, esp_tls_t *t) {
    if (!t || !hostname || hostlen <= 0 || hostlen > 253) return -1;
    if (bl_crt_bundle_is_available() != 1) {
        printf("[tls] refused: no certificate bundle\r\n");
        return -1;
    }
    char host[254];
    memcpy(host, hostname, (size_t)hostlen);
    host[hostlen] = 0;
    int timeout_ms = cfg && cfg->timeout_ms > 0 ? cfg->timeout_ms : 15000;

    char ip[16] = "";
    t->fd = hl_net_connect(host, port, timeout_ms, ip); /* cache -> system DNS -> public DNS fallback */
    if (t->fd < 0) return -1;

    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_entropy_init(&t->entropy);
    mbedtls_ctr_drbg_init(&t->drbg);
    t->ssl_ready = 1;
    static const char pers[] = "hl_esp_tls";
    int ret = mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy, (const unsigned char *)pers,
                                    sizeof(pers) - 1);
    if (ret == 0)
        ret = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret == 0 && bl_crt_bundle_attach(&t->conf) != 0) {
        printf("[tls] bundle attach failed\r\n");
        ret = -1;
    }
    if (ret == 0) {
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
        ret = mbedtls_ssl_setup(&t->ssl, &t->conf);
    }
    if (ret == 0) ret = mbedtls_ssl_set_hostname(&t->ssl, host);
    if (ret == 0) {
        mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
        while ((ret = mbedtls_ssl_handshake(&t->ssl)) != 0) {
            if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) break;
        }
    }
    if (ret == 0 && mbedtls_ssl_get_verify_result(&t->ssl) != 0) ret = -1;
    if (ret != 0) {
        printf("[tls] TLS to %s (%s) failed: -0x%04x verify=0x%lx\r\n", host, ip, (unsigned)(-ret),
               (unsigned long)mbedtls_ssl_get_verify_result(&t->ssl));
        return -1;
    }
    return 1;
}

/* P7.3a diagnostic (PSRAM build only): when the TLS write cannot make progress, say why. Upstream's write_all() gives a
 * frame 15 s and then tears the session down; on the first bulk transfer through the tunnel (5 MB, 2026-11-24) that
 * happened 7 times. Every 3 s of continuous WANT_WRITE this prints the state of the socket's TCP pcb:
 *   snd_wnd=0 with persist>0  -> the server stopped reading (its receive window is closed);
 *   nrtx>0 / unacked with snd_wnd>0 -> our segments or the server's ACKs are being lost (Wi-Fi / WRAM side).
 * Read-only: takes the lwIP core lock, copies a few fields, prints after unlocking. */
#if defined(CONFIG_PSRAM)
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/tcpip.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "mm.h"

void wl80211_mac_rx_flow_dump(void); /* Wi-Fi library, wl80211/macsw/wl80211_mac.h */

static TickType_t s_stall_t0, s_stall_last;
static int s_stalled;

static void hl_tls_stall_report(int fd, unsigned stalled_ms) {
    struct sockaddr_in la;
    socklen_t ll = sizeof(la);
    if (lwip_getsockname(fd, (struct sockaddr *)&la, &ll) != 0) return;
    u16_t lport = lwip_ntohs(la.sin_port);
    int found = 0, nun = 0, nus = 0;
    unsigned state = 0, snd_wnd = 0, snd_wnd_max = 0, cwnd = 0, ssthresh = 0, snd_buf = 0, qlen = 0, nrtx = 0, rto = 0,
             persist = 0, rcv_wnd = 0, inflight = 0, un0 = 0, dupacks = 0, un_ref = 0, un_off = 0;
    int rtime = 0, sa = 0, sv = 0;
    LOCK_TCPIP_CORE();
    for (struct tcp_pcb *pcb = tcp_active_pcbs; pcb != NULL; pcb = pcb->next) {
        if (pcb->local_port != lport) continue;
        found = 1; state = pcb->state; snd_wnd = pcb->snd_wnd; snd_wnd_max = pcb->snd_wnd_max; cwnd = pcb->cwnd;
        ssthresh = pcb->ssthresh; snd_buf = pcb->snd_buf; qlen = pcb->snd_queuelen; nrtx = pcb->nrtx; rto = pcb->rto;
        rtime = pcb->rtime; persist = pcb->persist_backoff; rcv_wnd = pcb->rcv_wnd; dupacks = pcb->dupacks;
        inflight = (unsigned)(pcb->snd_nxt - pcb->lastack);
        sa = pcb->sa; sv = pcb->sv;
        /* p7.3b: ref > 1 on the first unacked segment = the Wi-Fi driver still holds that pbuf, and lwIP then skips
         * its retransmission (tcp_output_segment_busy); off = its distance from the last ACK (0 = it is the hole). */
        if (pcb->unacked != NULL && pcb->unacked->p != NULL) {
            un_ref = pcb->unacked->p->ref;
            un_off = (unsigned)(lwip_ntohl(pcb->unacked->tcphdr->seqno) - pcb->lastack);
        }
        for (struct tcp_seg *g = pcb->unacked; g != NULL; g = g->next) { if (!nun) un0 = g->len; nun++; }
        for (struct tcp_seg *g = pcb->unsent; g != NULL; g = g->next) nus++;
        break;
    }
    UNLOCK_TCPIP_CORE();
    if (!found) { printf("[tlsdiag] stalled %u ms: no pcb for local port %u\r\n", stalled_ms, (unsigned)lport); return; }
    printf("[tlsdiag] write stalled %u ms: state=%u snd_wnd=%u (max %u) cwnd=%u ssthresh=%u inflight=%u snd_buf=%u "
           "qlen=%u unacked=%d(first %u B ref=%u off=%u) unsent=%d nrtx=%u rto=%u rtime=%d sa=%d sv=%d persist=%u dupacks=%u "
           "rcv_wnd=%u wram_free=%u ocram_free=%u\r\n", stalled_ms, state, snd_wnd, snd_wnd_max, cwnd, ssthresh, inflight,
           snd_buf, qlen, nun, un0, un_ref, un_off, nus, nrtx, rto, rtime, sa, sv, persist, dupacks, rcv_wnd,
           (unsigned)kfree_size(MM_HEAP_WRAM_0), (unsigned)kfree_size(MM_HEAP_OCRAM_0));
    /* p7.6: is the Wi-Fi driver out of receive buffers? Prints "[RX_FC] buf: <free>/<total> free, flow ON|OFF". */
    printf("[tlsdiag] rxpark on=%u now=%u peak=%u bytes=%u calls=%u full=%u; driver ", (unsigned)s_park.on,
           (unsigned)s_park.now, (unsigned)s_park.peak, (unsigned)s_park.bytes, (unsigned)s_park.calls,
           (unsigned)s_park.full);
    wl80211_mac_rx_flow_dump();
}

static void hl_tls_write_watch(int fd, int n) {
    TickType_t now = xTaskGetTickCount();
    if (n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_WANT_READ) {
        if (!s_stalled) { s_stalled = 1; s_stall_t0 = now; s_stall_last = now - pdMS_TO_TICKS(1500); return; }
        if ((now - s_stall_last) * portTICK_PERIOD_MS >= 3000) {   /* first report at 1.5 s, then every 3 s */
            s_stall_last = now;
            hl_tls_stall_report(fd, (unsigned)((now - s_stall_t0) * portTICK_PERIOD_MS));
        }
    } else {
        unsigned ms = s_stalled ? (unsigned)((now - s_stall_t0) * portTICK_PERIOD_MS) : 0;
        s_stalled = 0;
        if (ms >= 1500) printf("[tlsdiag] write resumed after %u ms (ret=%d)\r\n", ms, n);
    }
}
#else
#define hl_tls_write_watch(fd, n) ((void)0)
#endif

ssize_t esp_tls_conn_write(esp_tls_t *t, const void *data, size_t len) {
    if (!t || !t->ssl_ready) return -1;
    int n = mbedtls_ssl_write(&t->ssl, data, len);
    hl_tls_write_watch(t->fd, n);
    return n;
}

ssize_t esp_tls_conn_read(esp_tls_t *t, void *data, size_t len) {
    if (!t || !t->ssl_ready) return -1;
    int n = mbedtls_ssl_read(&t->ssl, data, len);
    if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
    return n;
}

ssize_t esp_tls_get_bytes_avail(esp_tls_t *t) {
    if (!t || !t->ssl_ready) return -1;
#if defined(CONFIG_PSRAM)
    /* parked bytes are not visible to select() on the socket: report them so upstream's idle_wait() does not sleep */
    return (ssize_t)(mbedtls_ssl_get_bytes_avail(&t->ssl) + t->park_len);
#else
    return (ssize_t)mbedtls_ssl_get_bytes_avail(&t->ssl);
#endif
}

esp_err_t esp_tls_get_conn_sockfd(esp_tls_t *t, int *sockfd) {
    if (!t || !sockfd || t->fd < 0) return ESP_ERR_INVALID_ARG;
    *sockfd = t->fd;
    return ESP_OK;
}

int esp_tls_conn_destroy(esp_tls_t *t) {
    if (!t) return -1;
#if defined(CONFIG_PSRAM)
    s_stalled = 0; /* a stall that ended in teardown must not be reported as "resumed" by the next session */
#endif
    if (t->ssl_ready) {
        mbedtls_ssl_close_notify(&t->ssl);
        mbedtls_ssl_free(&t->ssl);
        mbedtls_ssl_config_free(&t->conf);
        mbedtls_ctr_drbg_free(&t->drbg);
        mbedtls_entropy_free(&t->entropy);
    }
    if (t->fd >= 0) lwip_close(t->fd);
#if defined(CONFIG_PSRAM)
    if (t->park) { kfree(t->park); s_park.now = 0; }
#endif
    free(t);
    return 0;
}
