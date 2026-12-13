/* HomeLink-616: DNS A-record codec (see port/include/hl_dns.h). No dynamic memory, bounds-checked everywhere. */
#include <string.h>
#include "hl_dns.h"

int hl_dns_build_query(uint8_t *buf, size_t cap, uint16_t id, const char *host) {
    if (!buf || !host) return -1;
    size_t hl = strlen(host);
    if (hl == 0 || hl > 253) return -1;
    if (cap < 12 + hl + 2 + 4) return -1;
    memset(buf, 0, 12);
    buf[0] = (uint8_t)(id >> 8);
    buf[1] = (uint8_t)id;
    buf[2] = 0x01; /* RD */
    buf[5] = 1;    /* QDCOUNT = 1 */
    size_t o = 12;
    const char *p = host;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : strlen(p);
        if (l == 0 || l > 63) {
            if (l == 0 && !dot) break; /* trailing dot */
            return -1;
        }
        buf[o++] = (uint8_t)l;
        memcpy(buf + o, p, l);
        o += l;
        p += l;
        if (*p == '.') p++;
    }
    buf[o++] = 0;
    buf[o++] = 0; buf[o++] = 1; /* QTYPE A */
    buf[o++] = 0; buf[o++] = 1; /* QCLASS IN */
    return (int)o;
}

/* Skips a (possibly compressed) name starting at *off. */
static int skip_name(const uint8_t *m, size_t len, size_t *off) {
    size_t o = *off;
    for (int guard = 0; guard < 128; guard++) {
        if (o >= len) return -1;
        uint8_t c = m[o];
        if (c == 0) {
            *off = o + 1;
            return 0;
        }
        if ((c & 0xC0) == 0xC0) {
            if (o + 1 >= len) return -1;
            *off = o + 2; /* pointer ends the name in this position */
            return 0;
        }
        if (c & 0xC0) return -1; /* reserved label types */
        o += 1 + c;
    }
    return -1;
}

int hl_dns_parse_a(const uint8_t *m, size_t len, uint16_t id, uint32_t *ips, int max) {
    if (!m || len < 12) return -1;
    if (m[0] != (uint8_t)(id >> 8) || m[1] != (uint8_t)id) return -1;
    if (!(m[2] & 0x80)) return -1; /* not a response */
    if (m[2] & 0x02) return -1;    /* TC: truncated */
    if (m[3] & 0x0F) return -1;    /* RCODE != NOERROR */
    unsigned qd = ((unsigned)m[4] << 8) | m[5];
    unsigned an = ((unsigned)m[6] << 8) | m[7];
    size_t o = 12;
    for (unsigned i = 0; i < qd; i++) {
        if (skip_name(m, len, &o) < 0 || o + 4 > len) return -1;
        o += 4;
    }
    int n = 0;
    for (unsigned i = 0; i < an; i++) {
        if (skip_name(m, len, &o) < 0 || o + 10 > len) return -1;
        unsigned type = ((unsigned)m[o] << 8) | m[o + 1];
        unsigned cls = ((unsigned)m[o + 2] << 8) | m[o + 3];
        unsigned rdl = ((unsigned)m[o + 8] << 8) | m[o + 9];
        o += 10;
        if (o + rdl > len) return -1;
        if (type == 1 && cls == 1 && rdl == 4 && n < max && ips) {
            uint32_t ip;
            memcpy(&ip, m + o, 4); /* already network byte order */
            ips[n++] = ip;
        }
        o += rdl;
    }
    return n;
}
