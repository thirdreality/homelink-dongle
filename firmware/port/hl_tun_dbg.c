/*
 * HomeLink-616 P7.2 TEST ONLY (built only with `make ... HL_TUNDBG=1`; never in a release image).
 *
 * Exercises the home-network tunnel DATA PLANE on a board without the cloud: the real muse/tunnel_netif.c, the real
 * lwIP forwarding + NAPT and the real Wi-Fi, with this file standing in for the Noise tunnel stream (the "VM side").
 * The four noise_tunnel_* entry points tunnel_netif.c uses are redirected here with the linker's --wrap, so
 * noise_tunnel.cpp / noise_control.cpp are not involved and no PSRAM is needed (works on A2).
 *
 *   hl_tun start                      bring up the tunnel netif 10.42.0.1/24 (peer 10.42.0.2), NAPT on, link up
 *   hl_tun ping <ip> [n] [bytes]      ICMP echo from 10.42.0.2 through NAPT to a LAN host
 *   hl_tun udp <ip> [port] [name]     DNS A query (default port 53, name example.com) through NAPT
 *   hl_tun syn <ip> <port>            TCP SYN; reports open (SYN-ACK) or closed (RST), then resets the flow
 *   hl_tun http <ip> [port] [path]    one HTTP/1.0 GET over hand-built TCP, e.g. the hub's /api/ping
 *   hl_tun flood <ip> [s] [bytes] [w] echo flood, w packets in flight: loss, throughput, lowest WRAM free
 *   hl_tun uflood <ip> <port> [s] [bytes] [w]   the same with UDP datagrams against a UDP echo server
 *                                     (tools/hl_udpecho.py on a PC). Home routers rate-limit ICMP echo replies
 *                                     (about 200/s seen on 2026-11-22), so `flood` cannot measure throughput there.
 *   hl_tun stat                       tunnel counters, NAPT counters, heaps
 *
 * Every test prints one line ending in PASS or FAIL. Packets are built/parsed by port/hl_tun_pkt.c, which the host
 * test (tests_host/tunnel_p72) runs through the same tunnel_netif.c + lwIP NAPT.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/stats.h"
#include "lwip/lwip_napt.h"
#include "lwip/def.h"
#include "mm.h"
#include "shell.h"
#include "bflb_mtimer.h"
#include "tunnel_netif.h"
#include "noise_tunnel.h"
#include "hl_tun_pkt.h"

#define VM_IP  0x0A2A0002u /* 10.42.0.2, the address the Muse VM uses inside the tunnel (upstream app.c) */
#define TUN_IP 0x0A2A0001u /* 10.42.0.1 */
#define BATCH_CAP 3072     /* room for two full-size packets per batch back to the "VM" */

static noise_tunnel_packet_cb s_cb;
static uint8_t s_batch[BATCH_CAP];
static volatile int s_batch_busy;
static bool s_started;
static uint8_t s_sh_frame[2 + 1500]; /* built and injected by the shell task */
static uint8_t s_tx_frame[2 + 256];  /* built and injected by tun_tx (HTTP ACKs) */
static uint16_t s_next_port = 40000;
static uint16_t s_next_id = 0x4c00;

static struct {
    volatile uint32_t pkts, bytes, bad_csum, unparsed, batches;
} s_rx;

/* What the running test waits for. Written by the shell task before it sends, read by tun_tx. */
typedef void (*rx_handler_t)(const hl_tun_pkt_t *p);
static volatile rx_handler_t s_handler;
static struct {
    uint32_t peer;
    uint16_t id, port;
    volatile int got;        /* 1 = expected answer, 2 = TCP RST */
    volatile uint32_t count; /* flood: echo replies */
    volatile uint64_t t_us;
    hl_tun_pkt_t info;
} s_wait;
static hl_tun_http_t s_http;

/* ------------------------------------------------------------------ the "Noise tunnel" side (linker --wrap) */
void __wrap_noise_tunnel_set_packet_cb(noise_tunnel_packet_cb cb) { s_cb = cb; }

uint8_t *__wrap_noise_tunnel_acquire_batch(size_t *cap) {
    if (s_batch_busy) return NULL;
    s_batch_busy = 1;
    *cap = sizeof(s_batch);
    return s_batch;
}

void __wrap_noise_tunnel_abort_batch(uint8_t *buf) {
    (void)buf;
    s_batch_busy = 0;
}

/* Runs on tun_tx (4 KB stack): no printf here, results are picked up by the shell task. */
bool __wrap_noise_tunnel_commit_batch(uint8_t *buf, size_t len) {
    size_t off = 0;
    s_rx.batches++;
    while (off + 2 <= len) {
        size_t pl = (size_t)buf[off] | ((size_t)buf[off + 1] << 8);
        off += 2;
        if (pl == 0 || off + pl > len) break;
        hl_tun_pkt_t p;
        s_rx.pkts++;
        s_rx.bytes += (uint32_t)pl;
        if (!hl_tun_parse(buf + off, pl, &p)) {
            s_rx.unparsed++;
        } else {
            if (!p.ip_csum_ok || !p.l4_csum_ok) s_rx.bad_csum++;
            rx_handler_t h = s_handler;
            if (h) h(&p);
        }
        off += pl;
    }
    s_batch_busy = 0;
    return true;
}

/* frame[2..] holds a packet of n bytes: add the [u16 LE] length and hand it to tunnel_netif as a one-packet batch */
static void vm_send(uint8_t *frame, size_t n) {
    if (n == 0 || !s_cb) return;
    frame[0] = (uint8_t)(n & 0xff);
    frame[1] = (uint8_t)(n >> 8);
    s_cb(frame, n + 2);
}

/* ------------------------------------------------------------------ handlers (tun_tx context) */
static void on_icmp(const hl_tun_pkt_t *p) {
    if (p->proto != HL_TUN_PROTO_ICMP || p->icmp_type != 0 || p->icmp_id != s_wait.id || p->src != s_wait.peer) return;
    s_wait.count++;
    if (!s_wait.got) {
        s_wait.info = *p;
        s_wait.t_us = bflb_mtimer_get_time_us();
        s_wait.got = 1;
    }
}

/* uflood: datagrams echoed by the server (its port in s_wait.port) back to our source port (s_wait.id) */
static void on_uecho(const hl_tun_pkt_t *p) {
    if (p->proto != HL_TUN_PROTO_UDP || p->src != s_wait.peer || p->sport != s_wait.port || p->dport != s_wait.id) return;
    s_wait.count++;
}

static void on_udp(const hl_tun_pkt_t *p) {
    if (p->proto != HL_TUN_PROTO_UDP || p->src != s_wait.peer || p->dport != s_wait.port || s_wait.got) return;
    s_wait.info = *p;
    s_wait.info.payload = NULL; /* the batch buffer is reused after this call */
    s_wait.id = p->payload_len >= 4 ? (uint16_t)(((p->payload[2] & 0x80) << 8) | (p->payload[3] & 0x0f)) : 0xffff;
    s_wait.t_us = bflb_mtimer_get_time_us();
    s_wait.got = 1;
}

static void on_syn(const hl_tun_pkt_t *p) {
    if (p->proto != HL_TUN_PROTO_TCP || p->src != s_wait.peer || p->dport != s_wait.port || s_wait.got) return;
    s_wait.info = *p;
    s_wait.info.payload = NULL;
    s_wait.t_us = bflb_mtimer_get_time_us();
    s_wait.got = (p->tcp_flags & HL_TUN_TCP_RST) ? 2 : 1;
}

static void on_http(const hl_tun_pkt_t *p) {
    size_t n = hl_tun_http_rx(&s_http, p, s_tx_frame + 2, sizeof(s_tx_frame) - 2);
    if (n) vm_send(s_tx_frame, n);
    if (s_http.state == HL_HTTP_DONE || s_http.state == HL_HTTP_RESET) {
        if (!s_wait.got) s_wait.t_us = bflb_mtimer_get_time_us();
        s_wait.got = 1;
    }
}

/* ------------------------------------------------------------------ shell side */
static bool wait_got(uint32_t timeout_ms) {
    TickType_t t0 = xTaskGetTickCount();
    while (!s_wait.got) {
        if ((TickType_t)(xTaskGetTickCount() - t0) > pdMS_TO_TICKS(timeout_ms)) return false;
        vTaskDelay(1);
    }
    return true;
}

static void arm(rx_handler_t h, uint32_t peer) {
    s_handler = NULL;
    memset(&s_wait, 0, sizeof(s_wait));
    s_wait.peer = peer;
    s_handler = h;
}

static void print_heaps(const char *tag) {
    printf("[tun] %s: ocram_free=%u ocram_largest=%u wram_free=%u wram_largest=%u\r\n", tag,
           (unsigned)kfree_size(MM_HEAP_OCRAM_0), (unsigned)kmax_free_size(MM_HEAP_OCRAM_0),
           (unsigned)kfree_size(MM_HEAP_WRAM_0), (unsigned)kmax_free_size(MM_HEAP_WRAM_0));
}

static bool parse_ip(const char *s, uint32_t *host_order) {
    ip4_addr_t a;
    if (!ip4addr_aton(s, &a)) return false;
    *host_order = lwip_ntohl(a.addr);
    return true;
}

static void cmd_start(void) {
    if (s_started) {
        printf("[tun] already started (netif idx %u)\r\n", (unsigned)tunnel_netif_index());
        return;
    }
    ip4_addr_t ip, mask, gw;
    ip.addr = lwip_htonl(TUN_IP);
    mask.addr = lwip_htonl(0xFFFFFF00u);
    gw.addr = lwip_htonl(VM_IP);
    print_heaps("before start");
    bool ok = tunnel_netif_start(&ip, &mask, &gw);
    if (ok) tunnel_netif_set_link(true);
    print_heaps("after start");
    s_started = ok && s_cb != NULL;
    printf("[tun] start: netif idx=%u wifi=%s cb=%d -> %s\r\n", (unsigned)tunnel_netif_index(),
           netif_default ? ip4addr_ntoa(netif_ip4_addr(netif_default)) : "none", s_cb != NULL,
           s_started ? "PASS" : "FAIL");
}

static void cmd_ping(uint32_t dst, int count, int size) {
    int got = 0;
    uint16_t id = s_next_id++;
    for (int seq = 1; seq <= count; seq++) {
        arm(on_icmp, dst);
        s_wait.id = id;
        size_t n = hl_tun_build_icmp_echo(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, id, (uint16_t)seq,
                                          (size_t)size);
        uint64_t t0 = bflb_mtimer_get_time_us();
        vm_send(s_sh_frame, n);
        if (n && wait_got(1000)) {
            unsigned us = (unsigned)(s_wait.t_us - t0);
            bool good = s_wait.info.ip_csum_ok && s_wait.info.l4_csum_ok && s_wait.info.dst == VM_IP
                        && s_wait.info.icmp_seq == seq && s_wait.info.payload_len == (size_t)size;
            printf("[tun] echo reply seq=%d bytes=%u time=%u.%03u ms ttl=%u %s\r\n", seq,
                   (unsigned)s_wait.info.total_len, us / 1000, us % 1000, (unsigned)s_wait.info.ttl,
                   good ? "ok" : "BAD (checksum/addr/seq/len)");
            if (good) got++;
        } else {
            printf("[tun] echo seq=%d: no reply in 1000 ms\r\n", seq);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    s_handler = NULL;
    printf("[tun] ping: sent=%d good=%d -> %s\r\n", count, got, got == count ? "PASS" : "FAIL");
}

static void cmd_udp(uint32_t dst, uint16_t port, const char *name) {
    uint8_t q[80];
    uint16_t sport = s_next_port++;
    uint16_t qid = (uint16_t)(0xD000 | (sport & 0xfff));
    size_t ql = hl_tun_build_dns_query(q, sizeof(q), qid, name);
    arm(on_udp, dst);
    s_wait.port = sport;
    size_t n = ql ? hl_tun_build_udp(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, sport, port, q, ql) : 0;
    uint64_t t0 = bflb_mtimer_get_time_us();
    vm_send(s_sh_frame, n);
    bool ok = n && wait_got(3000);
    s_handler = NULL;
    if (!ok) {
        printf("[tun] udp: no answer from port %u in 3000 ms -> FAIL\r\n", (unsigned)port);
        return;
    }
    unsigned us = (unsigned)(s_wait.t_us - t0);
    bool good = s_wait.info.ip_csum_ok && s_wait.info.l4_csum_ok && s_wait.info.dst == VM_IP
                && s_wait.info.sport == port;
    printf("[tun] udp: %u bytes from port %u in %u.%03u ms, dns response=%u rcode=%u -> %s\r\n",
           (unsigned)s_wait.info.payload_len, (unsigned)s_wait.info.sport, us / 1000, us % 1000,
           (unsigned)(s_wait.id >> 15), (unsigned)(s_wait.id & 0x0f), good ? "PASS" : "FAIL");
}

static void cmd_syn(uint32_t dst, uint16_t port) {
    uint16_t sport = s_next_port++;
    uint32_t isn = (uint32_t)bflb_mtimer_get_time_us();
    arm(on_syn, dst);
    s_wait.port = sport;
    size_t n = hl_tun_build_tcp(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, sport, port, isn, 0,
                                HL_TUN_TCP_SYN, NULL, 0);
    uint64_t t0 = bflb_mtimer_get_time_us();
    vm_send(s_sh_frame, n);
    bool ok = n && wait_got(3000);
    s_handler = NULL;
    if (!ok) {
        printf("[tun] syn: no answer from %u in 3000 ms (filtered or host down) -> FAIL\r\n", (unsigned)port);
        return;
    }
    unsigned us = (unsigned)(s_wait.t_us - t0);
    bool sane = s_wait.info.ip_csum_ok && s_wait.info.l4_csum_ok && s_wait.info.dst == VM_IP
                && s_wait.info.tcp_ack == isn + 1;
    if (s_wait.got == 2) {
        printf("[tun] syn: port %u closed (RST) in %u.%03u ms, NAPT path %s\r\n", (unsigned)port, us / 1000, us % 1000,
               sane ? "PASS" : "FAIL");
        return;
    }
    bool synack = (s_wait.info.tcp_flags & (HL_TUN_TCP_SYN | HL_TUN_TCP_ACK)) == (HL_TUN_TCP_SYN | HL_TUN_TCP_ACK);
    printf("[tun] syn: port %u open (SYN-ACK) in %u.%03u ms -> %s\r\n", (unsigned)port, us / 1000, us % 1000,
           (sane && synack) ? "PASS" : "FAIL");
    n = hl_tun_build_tcp(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, sport, port, isn + 1, 0, HL_TUN_TCP_RST,
                         NULL, 0);
    vm_send(s_sh_frame, n); /* let the peer and the NAPT entry go */
}

static void cmd_http(uint32_t dst, const char *dst_str, uint16_t port, const char *path) {
    uint16_t sport = s_next_port++;
    arm(NULL, dst);
    size_t n = hl_tun_http_start(&s_http, s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, sport, port,
                                 (uint32_t)bflb_mtimer_get_time_us(), dst_str, path);
    if (!n) {
        printf("[tun] http: request too long -> FAIL\r\n");
        return;
    }
    s_handler = on_http;
    uint32_t bad0 = s_rx.bad_csum;
    uint64_t t0 = bflb_mtimer_get_time_us();
    vm_send(s_sh_frame, n);
    bool fin = wait_got(8000);
    s_handler = NULL;
    unsigned us = (unsigned)((fin ? s_wait.t_us : bflb_mtimer_get_time_us()) - t0);
    const char *st = s_http.state == HL_HTTP_DONE ? "closed by server" : s_http.state == HL_HTTP_RESET ? "RESET"
                   : s_http.state == HL_HTTP_SYN_SENT ? "no SYN-ACK" : "timeout waiting for data/FIN";
    bool good = s_http.state == HL_HTTP_DONE && !strncmp(s_http.first_line, "HTTP/", 5) && s_rx.bad_csum == bad0;
    printf("[tun] http: GET %s -> \"%s\", %u bytes, %s, %u.%03u ms, out_of_order=%u bad_csum=%u -> %s\r\n", path,
           s_http.first_line, (unsigned)s_http.body_bytes, st, us / 1000, us % 1000, s_http.out_of_order,
           (unsigned)(s_rx.bad_csum - bad0), good ? "PASS" : "FAIL");
    if (s_http.state == HL_HTTP_REQ_SENT || s_http.state == HL_HTTP_SYN_SENT) {
        n = hl_tun_build_tcp(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, sport, port, s_http.snd_nxt, 0,
                             HL_TUN_TCP_RST, NULL, 0);
        vm_send(s_sh_frame, n);
    }
    s_http.state = HL_HTTP_IDLE;
}

/* udp_port == 0: ICMP echo flood; otherwise UDP datagrams to an echo server on that port */
static void cmd_flood(uint32_t dst, int secs, int size, int window, uint16_t udp_port) {
    uint16_t id = udp_port ? s_next_port++ : s_next_id++;
    const char *tag = udp_port ? "uflood" : "flood";
    uint32_t sent = 0, bad0 = s_rx.bad_csum;
    tunnel_stats_t a, b;
    tunnel_netif_get_stats(&a);
    size_t wram_min = kfree_size(MM_HEAP_WRAM_0), ocram_min = kfree_size(MM_HEAP_OCRAM_0);
    arm(NULL, dst);
    s_wait.id = id;
    s_wait.port = udp_port;
    s_wait.got = 1; /* only count */
    s_handler = udp_port ? on_uecho : on_icmp;
    uint64_t t0 = bflb_mtimer_get_time_us(), end = t0 + (uint64_t)secs * 1000000u;
    uint32_t forgiven = 0, last = 0;
    TickType_t progress = xTaskGetTickCount();
    while (bflb_mtimer_get_time_us() < end) {
        uint32_t c = s_wait.count;
        if (c != last) {
            last = c;
            progress = xTaskGetTickCount();
        }
        if ((int)(sent - c - forgiven) < window) {
            size_t n = udp_port ? hl_tun_build_udp(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, id, udp_port, NULL,
                                                   (size_t)size)
                                : hl_tun_build_icmp_echo(s_sh_frame + 2, sizeof(s_sh_frame) - 2, VM_IP, dst, id,
                                                         (uint16_t)sent, (size_t)size);
            vm_send(s_sh_frame, n);
            sent++;
        } else {
            vTaskDelay(1);
            /* nothing came back for 50 ms: treat what is in flight as lost so the window opens again */
            if ((TickType_t)(xTaskGetTickCount() - progress) > pdMS_TO_TICKS(50)) {
                forgiven = sent - c;
                progress = xTaskGetTickCount();
            }
        }
        size_t w = kfree_size(MM_HEAP_WRAM_0), o = kfree_size(MM_HEAP_OCRAM_0);
        if (w < wram_min) wram_min = w;
        if (o < ocram_min) ocram_min = o;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    s_handler = NULL;
    tunnel_netif_get_stats(&b);
    uint32_t back = s_wait.count; /* echo replies that made it back through NAPT and the tunnel netif */
    unsigned ms = (unsigned)((bflb_mtimer_get_time_us() - t0) / 1000);
    unsigned kbps = ms ? (unsigned)((uint64_t)back * (unsigned)(size + 28) * 8u / ms) : 0;
    unsigned loss10 = sent ? (unsigned)((uint64_t)(sent - (back > sent ? sent : back)) * 1000u / sent) : 0;
    printf("[tun] %s: %u s, %d B payload, window %d: sent=%u replies=%u loss=%u.%u%% rate=%u kbit/s each way\r\n", tag,
           ms / 1000, size, window, (unsigned)sent, (unsigned)back, loss10 / 10, loss10 % 10, kbps);
    printf("[tun] %s: tunnel tx_dropped=%u bad_csum=%u wram_free_min=%u ocram_free_min=%u -> %s\r\n", tag,
           (unsigned)(b.tx_dropped - a.tx_dropped), (unsigned)(s_rx.bad_csum - bad0), (unsigned)wram_min,
           (unsigned)ocram_min, (back > 0 && s_rx.bad_csum == bad0) ? "PASS" : "FAIL");
}

static void cmd_stat(void) {
    tunnel_stats_t t;
    struct stats_ip_napt ns;
    memset(&ns, 0, sizeof(ns));
    tunnel_netif_get_stats(&t);
    ip_napt_get_stats(&ns);
    printf("[tun] netif idx=%u: from_vm pkts=%u bytes=%u | to_vm pkts=%u bytes=%u dropped=%u\r\n",
           (unsigned)tunnel_netif_index(), (unsigned)t.rx_pkts, (unsigned)t.rx_bytes, (unsigned)t.tx_pkts,
           (unsigned)t.tx_bytes, (unsigned)t.tx_dropped);
    printf("[tun] harness rx: pkts=%u bytes=%u batches=%u bad_csum=%u unparsed=%u\r\n", (unsigned)s_rx.pkts,
           (unsigned)s_rx.bytes, (unsigned)s_rx.batches, (unsigned)s_rx.bad_csum, (unsigned)s_rx.unparsed);
    printf("[tun] napt: tcp=%u udp=%u icmp=%u forced_evictions=%u (table %u)\r\n", (unsigned)ns.nr_active_tcp,
           (unsigned)ns.nr_active_udp, (unsigned)ns.nr_active_icmp, (unsigned)ns.nr_forced_evictions,
           (unsigned)IP_NAPT_MAX);
    print_heaps("now");
}

static int clampi(const char *s, int lo, int hi, int def) {
    if (!s) return def;
    int v = atoi(s);
    return v < lo ? lo : v > hi ? hi : v;
}

static int hl_tun_cmd(int argc, char **argv) {
    uint32_t dst = 0;
    const char *sub = argc >= 2 ? argv[1] : "";
    if (!strcmp(sub, "start")) {
        cmd_start();
        return 0;
    }
    if (!strcmp(sub, "stat")) {
        cmd_stat();
        return 0;
    }
    bool known = !strcmp(sub, "ping") || !strcmp(sub, "udp") || !strcmp(sub, "syn") || !strcmp(sub, "http")
                 || !strcmp(sub, "flood") || !strcmp(sub, "uflood");
    if (!known || argc < 3 || !parse_ip(argv[2], &dst)) {
        printf("usage: hl_tun start | stat | ping <ip> [n] [bytes] | udp <ip> [port] [name] | syn <ip> <port> |"
               " http <ip> [port] [path] | flood <ip> [s] [bytes] [window] | uflood <ip> <port> [s] [bytes] [window]"
               "   (TEST ONLY)\r\n");
        return 0;
    }
    if (!s_started) {
        printf("[tun] run `hl_tun start` first\r\n");
        return 0;
    }
    if (!strcmp(sub, "ping")) {
        cmd_ping(dst, clampi(argc > 3 ? argv[3] : NULL, 1, 100, 4), clampi(argc > 4 ? argv[4] : NULL, 0, 1252, 56));
    } else if (!strcmp(sub, "udp")) {
        cmd_udp(dst, (uint16_t)clampi(argc > 3 ? argv[3] : NULL, 1, 65535, 53), argc > 4 ? argv[4] : "example.com");
    } else if (!strcmp(sub, "syn")) {
        if (argc < 4) {
            printf("usage: hl_tun syn <ip> <port>\r\n");
            return 0;
        }
        cmd_syn(dst, (uint16_t)clampi(argv[3], 1, 65535, 80));
    } else if (!strcmp(sub, "http")) {
        cmd_http(dst, argv[2], (uint16_t)clampi(argc > 3 ? argv[3] : NULL, 1, 65535, 80), argc > 4 ? argv[4] : "/");
    } else if (!strcmp(sub, "uflood")) {
        if (argc < 4) {
            printf("usage: hl_tun uflood <ip> <port> [s] [bytes] [window]\r\n");
            return 0;
        }
        cmd_flood(dst, clampi(argc > 4 ? argv[4] : NULL, 1, 60, 5), clampi(argc > 5 ? argv[5] : NULL, 0, 1252, 1000),
                  clampi(argc > 6 ? argv[6] : NULL, 1, 12, 4), (uint16_t)clampi(argv[3], 1, 65535, 5005));
    } else {
        cmd_flood(dst, clampi(argc > 3 ? argv[3] : NULL, 1, 60, 5), clampi(argc > 4 ? argv[4] : NULL, 0, 1252, 1000),
                  clampi(argc > 5 ? argv[5] : NULL, 1, 12, 4), 0);
    }
    return 0;
}
SHELL_CMD_EXPORT_ALIAS(hl_tun_cmd, hl_tun, P7.2 TEST ONLY tunnel data plane: start|stat|ping|udp|syn|http|flood|uflood);
