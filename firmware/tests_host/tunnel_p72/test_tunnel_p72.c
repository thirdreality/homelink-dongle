/* HomeLink-616 P7.2 host test: muse/tunnel_netif.c (upstream + patches/0002, + port/include/hl_tunnel_port.h) on the
 * SDK's real lwIP (core + ipv4 + NAPT, NO_SYS) with a fake Noise tunnel on one side and a captured "Wi-Fi" Ethernet
 * netif on the other. Packets are built by port/hl_tun_pkt.c (the board harness's own code) and checked with an
 * independent checksum implementation in this file.
 *
 *   VM 10.42.0.2 --[u16 len][pkt] batches--> tunnel netif 10.42.0.1 --NAPT--> wifi 192.168.1.47 --> peer 192.168.1.50
 *
 * Output: one "OK name" / "ERR name" line per check on stdout; firmware log lines go to stderr.
 * Not covered (target only): tcpip_thread hand-over, real task scheduling, WRAM limits. */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/ip.h"
#include "lwip/timeouts.h"
#include "lwip/stats.h"
#include "lwip/lwip_napt.h"
#include "netif/ethernet.h"

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "esp_log.h"
#include "tunnel_netif.h"
#include "noise_tunnel.h"
#include "hl_tun_pkt.h"

#define VM   0x0A2A0002u
#define TUN  0x0A2A0001u
#define WIFI 0xC0A8012Fu
#define PEER 0xC0A80132u
#define GWIP 0xC0A80101u

static int n_ok, n_err;
#define CHK(name, cond) do { if (cond) { n_ok++; printf("OK %s\n", name); } else { n_err++; printf("ERR %s (line %d)\n", name, __LINE__); } } while (0)

/* ---------------------------------------------------------------- clock + log */
static uint32_t now_ms = 1000;
u32_t sys_now(void) { return now_ms; }
TickType_t xTaskGetTickCount(void) { return now_ms; }
uint32_t esp_log_timestamp(void) { return now_ms; }
static char last_log[256];
void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...) {
    (void)level; (void)tag;
    va_list ap;
    va_start(ap, format);
    vsnprintf(last_log, sizeof(last_log), format, ap);
    va_end(ap);
    fputs(last_log, stderr);
}

/* ---------------------------------------------------------------- FreeRTOS fake */
struct hl_fake_q { size_t item, cap, n, head; uint8_t *buf; };
static jmp_buf task_jmp;
static int in_task;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item) {
    struct hl_fake_q *q = calloc(1, sizeof(*q));
    q->item = item; q->cap = len; q->buf = calloc(len, item);
    return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    (void)wait;
    if (q->n == q->cap) return pdFALSE;
    memcpy(q->buf + ((q->head + q->n) % q->cap) * q->item, item, q->item);
    q->n++;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) {
    if (q->n == 0) {
        if (wait == portMAX_DELAY) {
            if (in_task) longjmp(task_jmp, 1);   /* the task would block forever: hand control back to the test */
            abort();
        }
        now_ms += wait;
        return pdFALSE;
    }
    memcpy(item, q->buf + q->head * q->item, q->item);
    q->head = (q->head + 1) % q->cap;
    q->n--;
    return pdTRUE;
}
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t t) { (void)t; return 512; }
const char *pcTaskGetName(TaskHandle_t t) { (void)t; return "tun_tx"; }
static TaskFunction_t task_fn;
static size_t task_stack_bytes;
BaseType_t hl_task_create_guarded(TaskFunction_t fn, const char *name, size_t stack_bytes, void *arg,
                                  UBaseType_t prio, TaskHandle_t *handle) {
    (void)name; (void)arg; (void)prio;
    task_fn = fn; task_stack_bytes = stack_bytes;
    if (handle) *handle = (TaskHandle_t)&task_fn;
    return pdPASS;
}
static void run_tx_task(void) {
    in_task = 1;
    if (!setjmp(task_jmp)) task_fn(NULL);
    in_task = 0;
}

/* ---------------------------------------------------------------- heap_caps (as port/hl_esp_port.c: plain malloc) */
static size_t slot_bytes;
void *heap_caps_malloc(size_t size, uint32_t caps) { (void)caps; slot_bytes += size; return malloc(size); }

/* ---------------------------------------------------------------- fake Noise tunnel (the "VM side") */
static noise_tunnel_packet_cb pkt_cb;
static uint8_t batch_buf[8192];
static int batch_busy, batch_deny, n_abort, n_commit, frame_errs;
static size_t max_batch_bytes, max_batch_pkts;
#define MAXPK 400
static struct { uint8_t d[1600]; size_t n; } tun_rx[MAXPK], wifi_tx[MAXPK];
static int n_tun_rx, n_wifi_tx, n_wifi_arp;
void noise_tunnel_set_packet_cb(noise_tunnel_packet_cb cb) { pkt_cb = cb; }
/* SYNC 14aa2e13: tunnel_netif.c registers a tunnel-open callback (it resets the relay state). Kept so the test can
 * fire it; nothing in the 4268880-era checks depends on it. */
static void (*open_cb)(void);
void noise_tunnel_set_open_cb(void (*cb)(void)) { open_cb = cb; }
/* SYNC 14aa2e13: needed by muse/tunnel_relay.c. Only tunnel_relay_forward() (net.forward, not called here) asks. */
bool noise_tunnel_is_connected(void) { return pkt_cb != NULL; }
uint8_t *noise_tunnel_acquire_batch(size_t *cap) {
    if (batch_deny || batch_busy) return NULL;
    batch_busy = 1;
    *cap = sizeof(batch_buf);
    return batch_buf;
}
bool noise_tunnel_commit_batch(uint8_t *buf, size_t len) {
    size_t off = 0, cnt = 0;
    n_commit++;
    if (len > max_batch_bytes) max_batch_bytes = len;
    while (off + 2 <= len) {
        size_t pl = (size_t)buf[off] | ((size_t)buf[off + 1] << 8);
        off += 2;
        if (pl == 0 || off + pl > len || pl > sizeof(tun_rx[0].d)) { frame_errs++; break; }
        if (n_tun_rx < MAXPK) { memcpy(tun_rx[n_tun_rx].d, buf + off, pl); tun_rx[n_tun_rx++].n = pl; }
        off += pl; cnt++;
    }
    if (off != len) frame_errs++;
    if (cnt > max_batch_pkts) max_batch_pkts = cnt;
    batch_busy = 0;
    return true;
}
void noise_tunnel_abort_batch(uint8_t *buf) { (void)buf; n_abort++; batch_busy = 0; }

/* ---------------------------------------------------------------- "Wi-Fi" netif */
static struct netif wifi;
/* SYNC 14aa2e13: muse/tunnel_relay.c asks wifi_mgr for the LAN netif (esp_netif_t is struct netif on this port). */
struct netif *wifi_mgr_get_netif(void) { return &wifi; }
static const struct eth_addr peer_mac = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x50}};
static const uint8_t wifi_mac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x47};
static uint8_t last_eth_dst[6];
static err_t wifi_linkoutput(struct netif *n, struct pbuf *p) {
    (void)n;
    uint8_t f[1700];
    if (p->tot_len > sizeof(f) || p->tot_len < 14) return ERR_BUF;
    pbuf_copy_partial(p, f, p->tot_len, 0);
    if (f[12] == 0x08 && f[13] == 0x00) {
        memcpy(last_eth_dst, f, 6);
        if (n_wifi_tx < MAXPK) { memcpy(wifi_tx[n_wifi_tx].d, f + 14, p->tot_len - 14); wifi_tx[n_wifi_tx++].n = p->tot_len - 14; }
    } else {
        n_wifi_arp++;
    }
    return ERR_OK;
}
static err_t wifi_init(struct netif *n) {
    n->name[0] = 'w'; n->name[1] = 'l';
    memcpy(n->hwaddr, wifi_mac, 6); n->hwaddr_len = 6; n->mtu = 1500;
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_LINK_UP;
    n->output = etharp_output; n->linkoutput = wifi_linkoutput;
    return ERR_OK;
}
static int tcpip_inputs;
err_t tcpip_input(struct pbuf *p, struct netif *inp) { tcpip_inputs++; return ip_input(p, inp); }

static void wifi_feed(const uint8_t *ip, size_t n) {       /* a frame arriving from the LAN */
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(n + 14), PBUF_RAM);
    uint8_t h[14];
    memcpy(h, wifi_mac, 6); memcpy(h + 6, peer_mac.addr, 6); h[12] = 0x08; h[13] = 0x00;
    pbuf_take(p, h, 14);
    pbuf_take_at(p, ip, (u16_t)n, 14);
    if (wifi.input(p, &wifi) != ERR_OK) pbuf_free(p);
}
static uint8_t vb[9000];
static void vm_send(const uint8_t *pkt, size_t n) {         /* one packet = one batch from the VM */
    size_t l = hl_tun_frame_append(vb, sizeof(vb), 0, pkt, n);
    pkt_cb(vb, l);
}
static void reset_caps(void) { n_tun_rx = n_wifi_tx = 0; }

/* ---------------------------------------------------------------- independent checksum reference */
static uint16_t ref_sum(const uint8_t *p, size_t n, uint32_t s) {
    for (size_t i = 0; i < n; i++) s += (i & 1) ? p[i] : ((uint32_t)p[i] << 8);
    while (s > 0xffff) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)s;
}
static bool ref_ok(const uint8_t *pkt, size_t n) {          /* IP header + L4 checksum both valid */
    if (n < 20) return false;
    size_t ihl = (pkt[0] & 15) * 4u, total = ((size_t)pkt[2] << 8) | pkt[3];
    if (total != n) return false;
    if (ref_sum(pkt, ihl, 0) != 0xffff) return false;
    uint8_t ps[12];
    memcpy(ps, pkt + 12, 8); ps[8] = 0; ps[9] = pkt[9]; ps[10] = (uint8_t)((n - ihl) >> 8); ps[11] = (uint8_t)(n - ihl);
    uint32_t s = pkt[9] == 1 ? 0 : ref_sum(ps, 12, 0);
    return ref_sum(pkt + ihl, n - ihl, s) == 0xffff;
}
static void ref_fix(uint8_t *pkt, size_t n) {               /* recompute both checksums (test-built replies) */
    size_t ihl = (pkt[0] & 15) * 4u;
    pkt[10] = pkt[11] = 0;
    uint16_t c = (uint16_t)~ref_sum(pkt, ihl, 0);
    pkt[10] = (uint8_t)(c >> 8); pkt[11] = (uint8_t)c;
    if (pkt[9] == 1) {
        pkt[ihl + 2] = pkt[ihl + 3] = 0;
        c = (uint16_t)~ref_sum(pkt + ihl, n - ihl, 0);
        pkt[ihl + 2] = (uint8_t)(c >> 8); pkt[ihl + 3] = (uint8_t)c;
    }
}
static size_t mk_echo_reply(uint8_t *out, const uint8_t *req, size_t n, uint16_t seq) {
    memcpy(out, req, n);
    memcpy(out + 12, req + 16, 4); memcpy(out + 16, req + 12, 4);
    out[8] = 64; out[20] = 0;
    out[26] = (uint8_t)(seq >> 8); out[27] = (uint8_t)seq;
    ref_fix(out, n);
    return n;
}

int main(void) {
    uint8_t a[1600], b[1600];
    hl_tun_pkt_t i1, i2;
    size_t n, m;

    /* ---- [U] packet builders against the independent reference */
    n = hl_tun_build_icmp_echo(a, sizeof(a), VM, PEER, 0x1234, 1, 56);
    CHK("unit: ICMP echo builder checksums valid (reference)", n == 84 && ref_ok(a, n));
    CHK("unit: parser agrees", hl_tun_parse(a, n, &i1) && i1.ip_csum_ok && i1.l4_csum_ok && i1.icmp_type == 8
        && i1.icmp_id == 0x1234 && i1.icmp_seq == 1 && i1.src == VM && i1.dst == PEER && i1.payload_len == 56);
    n = hl_tun_build_tcp(a, sizeof(a), VM, PEER, 40001, 80, 111, 222, HL_TUN_TCP_SYN, NULL, 0);
    CHK("unit: TCP builder checksums valid (reference)", n == 40 && ref_ok(a, n));
    n = hl_tun_build_tcp(a, sizeof(a), VM, PEER, 40001, 80, 111, 222, HL_TUN_TCP_ACK, (const uint8_t *)"abc", 3);
    CHK("unit: TCP builder, odd payload length", n == 43 && ref_ok(a, n) && hl_tun_parse(a, n, &i1) && i1.l4_csum_ok
        && i1.payload_len == 3 && !memcmp(i1.payload, "abc", 3) && i1.tcp_seq == 111 && i1.tcp_ack == 222);
    n = hl_tun_build_udp(a, sizeof(a), VM, PEER, 5353, 53, (const uint8_t *)"hello", 5);
    CHK("unit: UDP builder checksums valid (reference)", n == 33 && ref_ok(a, n) && hl_tun_parse(a, n, &i1)
        && i1.l4_csum_ok && i1.sport == 5353 && i1.dport == 53);
    a[30] ^= 1;
    CHK("unit: parser flags a corrupted L4 checksum", hl_tun_parse(a, n, &i1) && !i1.l4_csum_ok && !ref_ok(a, n));
    CHK("unit: parser rejects truncated packet", !hl_tun_parse(a, 19, &i1) && !hl_tun_parse(a, n - 1, &i1));
    m = hl_tun_build_dns_query(b, sizeof(b), 0xBEEF, "example.com");
    CHK("unit: DNS query layout", m == 29 && b[0] == 0xBE && b[12] == 7 && !memcmp(b + 13, "example", 7) && b[20] == 3
        && b[24] == 0 && b[26] == 1 && b[28] == 1);
    CHK("unit: frame_append is [u16 LE][pkt] and refuses overflow", hl_tun_frame_append(b, 10, 0, a, 8) == 10
        && b[0] == 8 && b[1] == 0 && hl_tun_frame_append(b, 9, 0, a, 8) == 0);

    {   /* HTTP state machine corner cases (no network involved) */
        hl_tun_http_t u;
        hl_tun_pkt_t s;
        n = hl_tun_http_start(&u, a, sizeof(a), VM, PEER, 40500, 80, 1000, "h", "/");
        m = hl_tun_build_tcp(b, sizeof(b), PEER, VM, 80, 40500, 77, 999, HL_TUN_TCP_SYN | HL_TUN_TCP_ACK, NULL, 0);
        hl_tun_parse(b, m, &s);
        CHK("unit: http ignores a SYN-ACK that acknowledges the wrong sequence number",
            n == 40 && hl_tun_http_rx(&u, &s, a, sizeof(a)) == 0 && u.state == HL_HTTP_SYN_SENT);
        m = hl_tun_build_tcp(b, sizeof(b), PEER, VM, 80, 40501, 77, 1001, HL_TUN_TCP_SYN | HL_TUN_TCP_ACK, NULL, 0);
        hl_tun_parse(b, m, &s);
        CHK("unit: http ignores a segment of another flow", hl_tun_http_rx(&u, &s, a, sizeof(a)) == 0 && u.state == HL_HTTP_SYN_SENT);
        m = hl_tun_build_tcp(b, sizeof(b), PEER, VM, 80, 40500, 0, 1001, HL_TUN_TCP_RST | HL_TUN_TCP_ACK, NULL, 0);
        hl_tun_parse(b, m, &s);
        CHK("unit: http reports a refused connection (RST) and sends nothing more",
            hl_tun_http_rx(&u, &s, a, sizeof(a)) == 0 && u.state == HL_HTTP_RESET && hl_tun_http_rx(&u, &s, a, sizeof(a)) == 0);
        char longpath[200];
        memset(longpath, 'p', sizeof(longpath) - 1); longpath[0] = '/'; longpath[sizeof(longpath) - 1] = 0;
        CHK("unit: http refuses a request that does not fit its buffer", hl_tun_http_start(&u, a, sizeof(a), VM, PEER, 1, 80, 1, "h", longpath) == 0);
    }

    /* ---- bring-up */
    lwip_init();
    ip4_addr_t ip, mask, gw;
    ip.addr = PP_HTONL(WIFI); mask.addr = PP_HTONL(0xFFFFFF00u); gw.addr = PP_HTONL(GWIP);
    netif_add(&wifi, &ip, &mask, &gw, NULL, wifi_init, ethernet_input);
    netif_set_default(&wifi);
    netif_set_up(&wifi);
    ip4_addr_t peer; peer.addr = PP_HTONL(PEER);
    struct eth_addr pm = peer_mac;
    etharp_add_static_entry(&peer, &pm);

    ip.addr = PP_HTONL(TUN); gw.addr = PP_HTONL(VM);
    bool started = tunnel_netif_start(&ip, &mask, &gw);
    struct netif *tn = NULL;
    for (struct netif *x = netif_list; x; x = x->next) if (x->name[0] == 't' && x->name[1] == 'n') tn = x;
    CHK("start: tunnel_netif_start ok, netif added", started && tn && tunnel_netif_index() == tn->num);
    CHK("start: NAPT flag on the tunnel netif only", tn && tn->napt == 1 && wifi.napt == 0);
    CHK("start: NAPT enabled log line (upstream text)", strstr(last_log, "tunnel netif up") != NULL);
    CHK("start: tx task created with a 4096-BYTE stack via the guard", task_fn && task_stack_bytes == 4096);
    CHK("start: no-PSRAM slot pool is 16 x 1500 B", slot_bytes == 16 * 1500);
    CHK("start: packet callback registered", pkt_cb != NULL);
    tunnel_netif_set_link(true);

    /* ---- [1] ICMP out and back */
    reset_caps();
    n = hl_tun_build_icmp_echo(a, sizeof(a), VM, PEER, 0x1234, 1, 56);
    vm_send(a, n);
    CHK("icmp: one IPv4 frame leaves on Wi-Fi", n_wifi_tx == 1 && !memcmp(last_eth_dst, peer_mac.addr, 6));
    CHK("icmp: source rewritten to the Wi-Fi address, checksums valid", n_wifi_tx == 1
        && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1) && i1.src == WIFI && i1.dst == PEER && i1.icmp_type == 8
        && i1.icmp_id == 0x1234 && i1.ttl == 63 && ref_ok(wifi_tx[0].d, wifi_tx[0].n));
    m = mk_echo_reply(b, wifi_tx[0].d, wifi_tx[0].n, 1);
    wifi_feed(b, m);
    run_tx_task();
    CHK("icmp: reply comes back through the tunnel to 10.42.0.2", n_tun_rx == 1
        && hl_tun_parse(tun_rx[0].d, tun_rx[0].n, &i2) && i2.dst == VM && i2.src == PEER && i2.icmp_type == 0
        && i2.icmp_id == 0x1234 && ref_ok(tun_rx[0].d, tun_rx[0].n));
    tunnel_stats_t st;
    tunnel_netif_get_stats(&st);
    CHK("icmp: stats rx=1 tx=1 dropped=0", st.rx_pkts == 1 && st.tx_pkts == 1 && st.tx_dropped == 0 && st.rx_bytes == 84);

    /* ---- [2] UDP out and back (port mapped) */
    reset_caps();
    m = hl_tun_build_dns_query(b, sizeof(b), 0xBEEF, "example.com");
    n = hl_tun_build_udp(a, sizeof(a), VM, PEER, 5353, 53, b, m);
    vm_send(a, n);
    bool ok = n_wifi_tx == 1 && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1);
    CHK("udp: forwarded with Wi-Fi source, checksum valid", ok && i1.src == WIFI && i1.dport == 53
        && ref_ok(wifi_tx[0].d, wifi_tx[0].n) && i1.payload_len == m && !memcmp(i1.payload, b, m));
    uint16_t mp = i1.sport;
    n = hl_tun_build_udp(a, sizeof(a), PEER, WIFI, 53, mp, (const uint8_t *)"answer", 6);
    wifi_feed(a, n);
    run_tx_task();
    CHK("udp: answer restored to 10.42.0.2:5353, checksum valid", n_tun_rx == 1
        && hl_tun_parse(tun_rx[0].d, tun_rx[0].n, &i2) && i2.dst == VM && i2.dport == 5353 && i2.sport == 53
        && ref_ok(tun_rx[0].d, tun_rx[0].n) && !memcmp(i2.payload, "answer", 6));

    /* ---- [3] TCP: full HTTP GET with the harness state machine, peer scripted here */
    reset_caps();
    hl_tun_http_t h;
    const uint32_t isn = 0x10000000u, pisn = 5000;
    n = hl_tun_http_start(&h, a, sizeof(a), VM, PEER, 40123, 80, isn, "192.168.1.50", "/api/ping");
    vm_send(a, n);
    ok = n_wifi_tx == 1 && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1);
    CHK("tcp: SYN forwarded, source port mapped into 49152..61439, checksum valid", ok && i1.src == WIFI
        && i1.tcp_flags == HL_TUN_TCP_SYN && i1.tcp_seq == isn && i1.sport >= 49152 && i1.sport <= 61439
        && ref_ok(wifi_tx[0].d, wifi_tx[0].n));
    mp = i1.sport;
    n = hl_tun_build_tcp(a, sizeof(a), PEER, WIFI, 80, mp, pisn, isn + 1, HL_TUN_TCP_SYN | HL_TUN_TCP_ACK, NULL, 0);
    wifi_feed(a, n);
    run_tx_task();
    ok = n_tun_rx == 1 && hl_tun_parse(tun_rx[0].d, tun_rx[0].n, &i2);
    CHK("tcp: SYN-ACK restored to 10.42.0.2:40123, checksum valid", ok && i2.dst == VM && i2.dport == 40123
        && i2.tcp_ack == isn + 1 && ref_ok(tun_rx[0].d, tun_rx[0].n));
    n = hl_tun_http_rx(&h, &i2, a, sizeof(a));
    reset_caps();
    vm_send(a, n);
    ok = n_wifi_tx == 1 && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1);
    size_t rl = strlen(h.request);
    CHK("tcp: GET request reaches the LAN unchanged", ok && h.state == HL_HTTP_REQ_SENT && i1.sport == mp
        && i1.tcp_seq == isn + 1 && i1.tcp_ack == pisn + 1 && i1.payload_len == rl && !memcmp(i1.payload, h.request, rl)
        && !strncmp(h.request, "GET /api/ping HTTP/1.0\r\nHost: 192.168.1.50\r\n", 44) && ref_ok(wifi_tx[0].d, wifi_tx[0].n));
    uint8_t body[1200];
    memset(body, 'x', sizeof(body));
    memcpy(body, "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\n", 45);
    uint32_t pseq = pisn + 1, vack = isn + 1 + (uint32_t)rl;
    const size_t seg[2] = {300, 1200};
    bool acks_ok = true;
    for (int k = 0; k < 2; k++) {
        reset_caps();
        n = hl_tun_build_tcp(a, sizeof(a), PEER, WIFI, 80, mp, pseq, vack, HL_TUN_TCP_ACK | HL_TUN_TCP_PSH, body, seg[k]);
        wifi_feed(a, n);
        run_tx_task();
        ok = n_tun_rx == 1 && hl_tun_parse(tun_rx[0].d, tun_rx[0].n, &i2) && ref_ok(tun_rx[0].d, tun_rx[0].n);
        n = ok ? hl_tun_http_rx(&h, &i2, a, sizeof(a)) : 0;
        pseq += (uint32_t)seg[k];
        if (n) vm_send(a, n);
        acks_ok = acks_ok && n && n_wifi_tx == 1 && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1)
                  && i1.tcp_flags == HL_TUN_TCP_ACK && i1.tcp_ack == pseq && ref_ok(wifi_tx[0].d, wifi_tx[0].n);
    }
    CHK("tcp: two data segments (300 + 1200 B) delivered and ACKed through NAPT", acks_ok && h.body_bytes == 1500);
    reset_caps();
    n = hl_tun_build_tcp(a, sizeof(a), PEER, WIFI, 80, mp, pseq + 700, vack, HL_TUN_TCP_ACK, body, 100);
    wifi_feed(a, n);
    run_tx_task();
    ok = n_tun_rx == 1 && hl_tun_parse(tun_rx[0].d, tun_rx[0].n, &i2);
    n = ok ? hl_tun_http_rx(&h, &i2, a, sizeof(a)) : 0;
    CHK("tcp: out-of-order segment is not counted, ACK repeated", n && h.out_of_order == 1 && h.body_bytes == 1500
        && hl_tun_parse(a, n, &i1) && i1.tcp_ack == pseq);
    reset_caps();
    n = hl_tun_build_tcp(a, sizeof(a), PEER, WIFI, 80, mp, pseq, vack, HL_TUN_TCP_ACK | HL_TUN_TCP_FIN, NULL, 0);
    wifi_feed(a, n);
    run_tx_task();
    ok = n_tun_rx == 1 && hl_tun_parse(tun_rx[0].d, tun_rx[0].n, &i2);
    n = ok ? hl_tun_http_rx(&h, &i2, a, sizeof(a)) : 0;
    if (n) vm_send(a, n);
    CHK("tcp: FIN answered with FIN|ACK, flow done, status line captured", n && h.state == HL_HTTP_DONE
        && n_wifi_tx == 1 && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1)
        && i1.tcp_flags == (HL_TUN_TCP_ACK | HL_TUN_TCP_FIN) && i1.tcp_ack == pseq + 1
        && !strcmp(h.first_line, "HTTP/1.0 200 OK"));

    /* ---- [4] batching: 16 packets in one VM batch; replies coalesce on the way back */
    reset_caps();
    size_t off = 0;
    for (int k = 0; k < 16; k++) {
        n = hl_tun_build_icmp_echo(a, sizeof(a), VM, PEER, 0x2222, (uint16_t)(100 + k), 400);
        off = hl_tun_frame_append(vb, sizeof(vb), off, a, n);
    }
    pkt_cb(vb, off);
    CHK("batch: 16 packets in one batch all forwarded", off == 16 * 430 && n_wifi_tx == 16);
    n_commit = 0; max_batch_bytes = max_batch_pkts = 0; frame_errs = 0;
    for (int k = 0; k < 16; k++) { m = mk_echo_reply(b, wifi_tx[k].d, wifi_tx[k].n, (uint16_t)(100 + k)); wifi_feed(b, m); }
    run_tx_task();
    bool all = n_tun_rx == 16;
    for (int k = 0; k < n_tun_rx; k++) all = all && ref_ok(tun_rx[k].d, tun_rx[k].n) && hl_tun_parse(tun_rx[k].d, tun_rx[k].n, &i2) && i2.icmp_seq == 100 + k;
    CHK("batch: 16 replies delivered in order, framing valid", all && frame_errs == 0);
    CHK("batch: replies coalesced (fewer batches than packets, each <= 8192 B and <= 16 packets)", n_commit >= 1
        && n_commit < 16 && max_batch_bytes <= 8192 && max_batch_pkts <= 16);

    /* ---- [5] back-pressure */
    tunnel_netif_get_stats(&st);
    uint32_t d0 = st.tx_dropped, t0 = st.tx_pkts;
    reset_caps();
    for (int k = 0; k < 20; k++) { m = mk_echo_reply(b, wifi_tx[0].d, 428, (uint16_t)(200 + k)); wifi_feed(b, m); }
    tunnel_netif_get_stats(&st);
    CHK("pressure: 20 packets into a 16-slot pool -> 16 queued, 4 dropped and counted", st.tx_pkts - t0 == 16 && st.tx_dropped - d0 == 4);
    run_tx_task();
    CHK("pressure: the 16 queued packets are still delivered", n_tun_rx == 16);
    reset_caps();
    batch_deny = 1; n_commit = 0;
    tunnel_netif_get_stats(&st); d0 = st.tx_dropped;
    m = mk_echo_reply(b, wifi_tx[0].d, 428, 300); wifi_feed(b, m);
    run_tx_task();
    tunnel_netif_get_stats(&st);
    CHK("pressure: no batch buffer (session behind) -> dropped and counted, nothing committed", n_commit == 0 && n_tun_rx == 0 && st.tx_dropped - d0 == 1);
    batch_deny = 0;
    m = mk_echo_reply(b, wifi_tx[0].d, 428, 301); wifi_feed(b, m);
    run_tx_task();
    CHK("pressure: recovers once a buffer is free", n_tun_rx == 1);

    /* ---- [6] hostile / odd input */
    reset_caps();
    n = hl_tun_build_tcp(a, sizeof(a), PEER, WIFI, 4444, 50000, 1, 0, HL_TUN_TCP_SYN, NULL, 0);
    wifi_feed(a, n);
    run_tx_task();
    CHK("inbound: unsolicited LAN packet is not forwarded into the tunnel", n_tun_rx == 0);
    reset_caps();
    n = hl_tun_build_icmp_echo(a, sizeof(a), VM, PEER, 0x3333, 1, 32);
    off = hl_tun_frame_append(vb, sizeof(vb), 0, a, n);
    vb[off] = 0xff; vb[off + 1] = 0x7f; vb[off + 2] = 1;          /* claims 32767 bytes, 1 present */
    pkt_cb(vb, off + 3);
    CHK("malformed: good packet before a bad length is forwarded, the rest dropped", n_wifi_tx == 1);
    reset_caps();
    vb[0] = 0; vb[1] = 0; vb[2] = 0x45;
    pkt_cb(vb, 3);
    pkt_cb(vb, 1);
    pkt_cb(vb, 0);
    CHK("malformed: zero-length entry / 1-byte / empty batch forward nothing", n_wifi_tx == 0);
    reset_caps();
    n = hl_tun_build_udp(a, sizeof(a), VM, PEER, 7000, 9, NULL, 8);
    vm_send(a, n);
    hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1);
    mp = i1.sport;
    reset_caps();
    n = hl_tun_build_udp(a, sizeof(a), PEER, WIFI, 9, mp, NULL, 1253);      /* 1281 B, DF set */
    wifi_feed(a, n);
    run_tx_task();
    CHK("mtu: a mapped 1281-byte answer does not enter the tunnel (MTU 1280)", n == 1281 && n_tun_rx == 0);
    CHK("mtu: the LAN sender is told (ICMP fragmentation needed)", n_wifi_tx == 1
        && hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1) && i1.icmp_type == 3 && i1.icmp_code == 4 && i1.dst == PEER);
    reset_caps();
    n = hl_tun_build_udp(a, sizeof(a), PEER, WIFI, 9, mp, NULL, 1252);      /* exactly 1280 B */
    wifi_feed(a, n);
    run_tx_task();
    CHK("mtu: a 1280-byte answer is delivered", n == 1280 && n_tun_rx == 1 && tun_rx[0].n == 1280 && ref_ok(tun_rx[0].d, 1280));

    /* ---- [7] link state */
    reset_caps();
    n = hl_tun_build_icmp_echo(a, sizeof(a), VM, PEER, 0x4444, 1, 32);
    vm_send(a, n);
    uint8_t rq[100]; size_t rqn = wifi_tx[0].n; memcpy(rq, wifi_tx[0].d, rqn);
    tunnel_netif_set_link(false);
    reset_caps();
    m = mk_echo_reply(b, rq, rqn, 1); wifi_feed(b, m);
    run_tx_task();
    CHK("link: nothing is sent into the tunnel while the link is down", n_tun_rx == 0);
    tunnel_netif_set_link(true);
    m = mk_echo_reply(b, rq, rqn, 2); wifi_feed(b, m);
    run_tx_task();
    CHK("link: works again after link up", n_tun_rx == 1);

    /* ---- [8] NAPT ageing and table size */
    reset_caps();
    n = hl_tun_build_udp(a, sizeof(a), VM, PEER, 6000, 9, NULL, 8);
    vm_send(a, n);
    hl_tun_parse(wifi_tx[0].d, wifi_tx[0].n, &i1);
    mp = i1.sport;
    for (int k = 0; k < 12; k++) { now_ms += 1000; sys_check_timeouts(); }
    reset_caps();
    n = hl_tun_build_udp(a, sizeof(a), PEER, WIFI, 9, mp, NULL, 8);
    wifi_feed(a, n);
    run_tx_task();
    CHK("ageing: a UDP mapping idle for 12 s is gone (late answer not forwarded)", n_tun_rx == 0);
    reset_caps();
    for (int k = 0; k < 140; k++) {
        n = hl_tun_build_udp(a, sizeof(a), VM, PEER, (uint16_t)(20000 + k), 9, NULL, 8);
        vm_send(a, n);
        now_ms += 1;   /* eviction picks the entry with the largest age; entries of the same millisecond tie at 0 */
    }
    bool distinct = true;
    static uint8_t seen[65536];
    for (int k = 0; k < n_wifi_tx; k++) {
        hl_tun_parse(wifi_tx[k].d, wifi_tx[k].n, &i1);
        if (i1.src != WIFI || !ref_ok(wifi_tx[k].d, wifi_tx[k].n)) distinct = false;
        seen[i1.sport]++;
    }
    struct stats_ip_napt ns;
    memset(&ns, 0, sizeof(ns));
    ip_napt_get_stats(&ns);
    fprintf(stderr, "INFO 140 flows into a 128-entry table: forwarded=%d forced_evictions=%u active_udp=%u\n", n_wifi_tx,
            (unsigned)ns.nr_forced_evictions, (unsigned)ns.nr_active_udp);
    CHK("table: 140 flows into 128 entries -> all 140 forwarded with rewritten source, no crash", n_wifi_tx == 140 && distinct);
    CHK("table: oldest entries were evicted to make room", ns.nr_forced_evictions >= 12);

    tunnel_netif_get_stats(&st);
    fprintf(stderr, "INFO stats rx_pkts=%u tx_pkts=%u tx_dropped=%u tcpip_inputs=%d arp_frames=%d\n", (unsigned)st.rx_pkts,
            (unsigned)st.tx_pkts, (unsigned)st.tx_dropped, tcpip_inputs, n_wifi_arp);
    printf("P7.2 TUNNEL HOST TEST: %d/%d -> %s\n", n_ok, n_ok + n_err, n_err ? "FAIL" : "ALL PASS");
    return n_err ? 1 : 0;
}
