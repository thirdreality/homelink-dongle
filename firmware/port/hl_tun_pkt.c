/* HomeLink-616 P7.2 TEST ONLY: see port/include/hl_tun_pkt.h. Pure C. */
#include "hl_tun_pkt.h"
#include <stdio.h>
#include <string.h>

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)(v >> 16)); put16(p + 2, (uint16_t)v); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)get16(p) << 16) | get16(p + 2); }

static uint32_t sum16(const uint8_t *p, size_t n, uint32_t acc) {
    while (n > 1) { acc += get16(p); p += 2; n -= 2; }
    if (n) acc += (uint32_t)p[0] << 8;
    return acc;
}
static uint16_t fold(uint32_t acc) {
    while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
    return (uint16_t)~acc;
}
static uint32_t pseudo(uint32_t src, uint32_t dst, uint8_t proto, size_t l4len) {
    return (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + proto + (uint32_t)l4len;
}

static void ip_header(uint8_t *o, uint32_t src, uint32_t dst, uint8_t proto, size_t total) {
    static uint16_t ident = 0x4c00;
    o[0] = 0x45; o[1] = 0;
    put16(o + 2, (uint16_t)total);
    put16(o + 4, ident++);
    put16(o + 6, 0x4000);           /* DF */
    o[8] = 64; o[9] = proto;
    put16(o + 10, 0);
    put32(o + 12, src); put32(o + 16, dst);
    put16(o + 10, fold(sum16(o, 20, 0)));
}

size_t hl_tun_build_icmp_echo(uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t id, uint16_t seq,
                              size_t payload_len) {
    size_t total = 20 + 8 + payload_len;
    if (total > cap || total > 0xffff) return 0;
    uint8_t *ic = out + 20;
    ic[0] = 8; ic[1] = 0; put16(ic + 2, 0); put16(ic + 4, id); put16(ic + 6, seq);
    for (size_t i = 0; i < payload_len; i++) ic[8 + i] = (uint8_t)(i + seq);
    put16(ic + 2, fold(sum16(ic, 8 + payload_len, 0)));
    ip_header(out, src, dst, HL_TUN_PROTO_ICMP, total);
    return total;
}

size_t hl_tun_build_tcp(uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags, const uint8_t *payload, size_t payload_len) {
    size_t total = 20 + 20 + payload_len;
    if (total > cap || total > 0xffff) return 0;
    uint8_t *t = out + 20;
    put16(t, sport); put16(t + 2, dport); put32(t + 4, seq); put32(t + 8, ack);
    t[12] = 0x50; t[13] = flags; put16(t + 14, 4096); put16(t + 16, 0); put16(t + 18, 0);
    for (size_t i = 0; i < payload_len; i++) t[20 + i] = payload ? payload[i] : (uint8_t)i;
    put16(t + 16, fold(sum16(t, 20 + payload_len, pseudo(src, dst, HL_TUN_PROTO_TCP, 20 + payload_len))));
    ip_header(out, src, dst, HL_TUN_PROTO_TCP, total);
    return total;
}

size_t hl_tun_build_udp(uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                        const uint8_t *payload, size_t payload_len) {
    size_t total = 20 + 8 + payload_len;
    if (total > cap || total > 0xffff) return 0;
    uint8_t *u = out + 20;
    put16(u, sport); put16(u + 2, dport); put16(u + 4, (uint16_t)(8 + payload_len)); put16(u + 6, 0);
    for (size_t i = 0; i < payload_len; i++) u[8 + i] = payload ? payload[i] : (uint8_t)i;
    uint16_t c = fold(sum16(u, 8 + payload_len, pseudo(src, dst, HL_TUN_PROTO_UDP, 8 + payload_len)));
    put16(u + 6, c ? c : 0xffff);
    ip_header(out, src, dst, HL_TUN_PROTO_UDP, total);
    return total;
}

bool hl_tun_parse(const uint8_t *pkt, size_t len, hl_tun_pkt_t *o) {
    memset(o, 0, sizeof(*o));
    if (len < 20 || (pkt[0] >> 4) != 4) return false;
    size_t ihl = (size_t)(pkt[0] & 0x0f) * 4;
    size_t total = get16(pkt + 2);
    if (ihl < 20 || total < ihl || total > len) return false;
    if (get16(pkt + 6) & 0x3fff) return false;      /* fragments are not handled */
    o->proto = pkt[9]; o->ttl = pkt[8]; o->total_len = (uint16_t)total;
    o->src = get32(pkt + 12); o->dst = get32(pkt + 16);
    o->ip_csum_ok = fold(sum16(pkt, ihl, 0)) == 0;
    const uint8_t *l4 = pkt + ihl;
    size_t l4len = total - ihl;
    if (o->proto == HL_TUN_PROTO_ICMP) {
        if (l4len < 8) return false;
        o->icmp_type = l4[0]; o->icmp_code = l4[1]; o->icmp_id = get16(l4 + 4); o->icmp_seq = get16(l4 + 6);
        o->l4_csum_ok = fold(sum16(l4, l4len, 0)) == 0;
        o->payload = l4 + 8; o->payload_len = l4len - 8;
    } else if (o->proto == HL_TUN_PROTO_TCP) {
        if (l4len < 20) return false;
        size_t doff = (size_t)(l4[12] >> 4) * 4;
        if (doff < 20 || doff > l4len) return false;
        o->sport = get16(l4); o->dport = get16(l4 + 2); o->tcp_seq = get32(l4 + 4); o->tcp_ack = get32(l4 + 8);
        o->tcp_flags = l4[13];
        o->l4_csum_ok = fold(sum16(l4, l4len, pseudo(o->src, o->dst, HL_TUN_PROTO_TCP, l4len))) == 0;
        o->payload = l4 + doff; o->payload_len = l4len - doff;
    } else if (o->proto == HL_TUN_PROTO_UDP) {
        if (l4len < 8 || get16(l4 + 4) != l4len) return false;
        o->sport = get16(l4); o->dport = get16(l4 + 2);
        o->l4_csum_ok = get16(l4 + 6) == 0
                        || fold(sum16(l4, l4len, pseudo(o->src, o->dst, HL_TUN_PROTO_UDP, l4len))) == 0;
        o->payload = l4 + 8; o->payload_len = l4len - 8;
    } else {
        return false;
    }
    return true;
}

size_t hl_tun_frame_append(uint8_t *out, size_t cap, size_t off, const uint8_t *pkt, size_t len) {
    if (len == 0 || len > 0xffff || off + 2 + len > cap) return 0;
    out[off] = (uint8_t)(len & 0xff);
    out[off + 1] = (uint8_t)(len >> 8);
    memcpy(out + off + 2, pkt, len);
    return off + 2 + len;
}

size_t hl_tun_build_dns_query(uint8_t *out, size_t cap, uint16_t id, const char *name) {
    size_t n = strlen(name);
    if (n == 0 || n > 200 || cap < 12 + n + 2 + 4) return 0;
    memset(out, 0, 12);
    put16(out, id); put16(out + 2, 0x0100); put16(out + 4, 1);
    size_t o = 12;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : strlen(p);
        if (l == 0 || l > 63) return 0;
        out[o++] = (uint8_t)l;
        memcpy(out + o, p, l);
        o += l;
        p += l + (dot ? 1 : 0);
    }
    out[o++] = 0;
    put16(out + o, 1); put16(out + o + 2, 1);
    return o + 4;
}

size_t hl_tun_http_start(hl_tun_http_t *h, uint8_t *out, size_t cap, uint32_t src, uint32_t dst, uint16_t sport,
                         uint16_t dport, uint32_t isn, const char *host, const char *path) {
    memset(h, 0, sizeof(*h));
    int n = snprintf(h->request, sizeof(h->request), "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                     path, host);
    if (n <= 0 || (size_t)n >= sizeof(h->request)) return 0;
    h->src = src; h->dst = dst; h->sport = sport; h->dport = dport;
    h->snd_nxt = isn + 1;
    h->state = HL_HTTP_SYN_SENT;
    return hl_tun_build_tcp(out, cap, src, dst, sport, dport, isn, 0, HL_TUN_TCP_SYN, NULL, 0);
}

size_t hl_tun_http_rx(hl_tun_http_t *h, const hl_tun_pkt_t *s, uint8_t *out, size_t cap) {
    if (s->proto != HL_TUN_PROTO_TCP || s->src != h->dst || s->dst != h->src || s->sport != h->dport
        || s->dport != h->sport) {
        return 0;
    }
    if (h->state == HL_HTTP_DONE || h->state == HL_HTTP_RESET || h->state == HL_HTTP_IDLE) return 0;
    if (s->tcp_flags & HL_TUN_TCP_RST) {
        h->state = HL_HTTP_RESET;
        return 0;
    }
    if (h->state == HL_HTTP_SYN_SENT) {
        if ((s->tcp_flags & (HL_TUN_TCP_SYN | HL_TUN_TCP_ACK)) != (HL_TUN_TCP_SYN | HL_TUN_TCP_ACK)
            || s->tcp_ack != h->snd_nxt) {
            return 0;
        }
        h->rcv_nxt = s->tcp_seq + 1;
        size_t rl = strlen(h->request);
        /* the request rides on the ACK of the SYN-ACK: one packet instead of two */
        size_t n = hl_tun_build_tcp(out, cap, h->src, h->dst, h->sport, h->dport, h->snd_nxt, h->rcv_nxt,
                                    HL_TUN_TCP_ACK | HL_TUN_TCP_PSH, (const uint8_t *)h->request, rl);
        if (n) { h->snd_nxt += (uint32_t)rl; h->state = HL_HTTP_REQ_SENT; }
        return n;
    }
    /* HL_HTTP_REQ_SENT: collect in-order data, ACK it, close on FIN */
    bool fin = (s->tcp_flags & HL_TUN_TCP_FIN) != 0;
    if (s->payload_len == 0 && !fin) return 0;                     /* pure ACK of our request */
    if (s->tcp_seq != h->rcv_nxt) {                                /* lost or reordered: repeat our ACK */
        h->out_of_order++;
        return hl_tun_build_tcp(out, cap, h->src, h->dst, h->sport, h->dport, h->snd_nxt, h->rcv_nxt,
                                HL_TUN_TCP_ACK, NULL, 0);
    }
    if (s->payload_len) {
        if (h->body_bytes == 0) {
            size_t i = 0;
            while (i < s->payload_len && i < sizeof(h->first_line) - 1 && s->payload[i] != '\r'
                   && s->payload[i] != '\n') {
                h->first_line[i] = (char)s->payload[i];
                i++;
            }
            h->first_line[i] = 0;
        }
        h->body_bytes += s->payload_len;
        h->rcv_nxt += (uint32_t)s->payload_len;
    }
    uint8_t flags = HL_TUN_TCP_ACK;
    if (fin) {
        h->rcv_nxt += 1;
        flags |= HL_TUN_TCP_FIN;
    }
    size_t n = hl_tun_build_tcp(out, cap, h->src, h->dst, h->sport, h->dport, h->snd_nxt, h->rcv_nxt, flags, NULL, 0);
    if (fin) { h->snd_nxt += 1; h->state = HL_HTTP_DONE; }
    return n;
}
