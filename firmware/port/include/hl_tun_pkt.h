/* HomeLink-616 P7.2 TEST ONLY: hand-built IPv4 packets for the tunnel data-plane harness (port/hl_tun_dbg.c).
 * Pure C, no SDK or lwIP dependency, so the host test drives the same code through real lwIP NAPT.
 * All addresses and ports in this API are in HOST byte order (10.42.0.2 = 0x0A2A0002). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HL_TUN_PROTO_ICMP 1
#define HL_TUN_PROTO_TCP  6
#define HL_TUN_PROTO_UDP  17
#define HL_TUN_TCP_FIN 0x01
#define HL_TUN_TCP_SYN 0x02
#define HL_TUN_TCP_RST 0x04
#define HL_TUN_TCP_PSH 0x08
#define HL_TUN_TCP_ACK 0x10

typedef struct {
    uint8_t proto;
    uint8_t ttl;
    uint32_t src, dst;
    uint16_t total_len;
    bool ip_csum_ok, l4_csum_ok;
    uint16_t sport, dport;          /* TCP / UDP */
    uint8_t icmp_type, icmp_code;   /* ICMP */
    uint16_t icmp_id, icmp_seq;
    uint8_t tcp_flags;              /* TCP */
    uint32_t tcp_seq, tcp_ack;
    const uint8_t *payload;         /* L4 payload inside the parsed buffer */
    size_t payload_len;
} hl_tun_pkt_t;

/* Builders return the packet length, 0 if it does not fit. payload may be NULL (filled with a counting pattern). */
size_t hl_tun_build_icmp_echo(uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t id, uint16_t seq,
                              size_t payload_len);
size_t hl_tun_build_tcp(uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags, const uint8_t *payload, size_t payload_len);
size_t hl_tun_build_udp(uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                        const uint8_t *payload, size_t payload_len);
/* Parses one IPv4 packet and verifies the IP header checksum and the ICMP/TCP/UDP checksum. False if malformed. */
bool hl_tun_parse(const uint8_t *pkt, size_t len, hl_tun_pkt_t *out);
/* tunnel_netif batch framing: appends [u16 LE length][packet] at out+off. Returns the new offset, 0 if no room. */
size_t hl_tun_frame_append(uint8_t *out, size_t cap, size_t off, const uint8_t *pkt, size_t len);
/* Minimal DNS A query for `name` (id given); returns the UDP payload length, 0 if it does not fit. */
size_t hl_tun_build_dns_query(uint8_t *out, size_t cap, uint16_t id, const char *name);

/* One-shot HTTP/1.0 GET over hand-built TCP (in-order segments only; enough for a LAN device answering a small
 * page). Feed every received segment of the flow to hl_tun_http_rx(); it writes at most one reply packet. */
typedef enum { HL_HTTP_IDLE, HL_HTTP_SYN_SENT, HL_HTTP_REQ_SENT, HL_HTTP_DONE, HL_HTTP_RESET } hl_http_state_t;
typedef struct {
    hl_http_state_t state;
    uint32_t src, dst;
    uint16_t sport, dport;
    uint32_t snd_nxt, rcv_nxt;
    char request[160];
    size_t body_bytes;      /* TCP payload bytes received in order */
    char first_line[64];    /* status line of the answer */
    unsigned out_of_order;
} hl_tun_http_t;
/* Starts the flow: writes the SYN. */
size_t hl_tun_http_start(hl_tun_http_t *h, uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t sport,
                         uint16_t dport, uint32_t isn, const char *host, const char *path);
/* Returns the length of the packet written to out (0 = nothing to send). */
size_t hl_tun_http_rx(hl_tun_http_t *h, const hl_tun_pkt_t *seg, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif
