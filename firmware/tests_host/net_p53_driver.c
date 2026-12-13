
/* Driver for test_net_p53.py: port/hl_net.c + port/hl_dns.c on POSIX.
 *   dns-unit                       DNS codec unit tests (incl. random-input robustness under ASan)
 *   connect <host> <port> [<host> <port> ...]   sequential hl_net_connect calls; prints "OK <ip>" / "FAIL"
 * env: SYS_ANSWER=<ip>|fail (scripted system resolver), HL_DNS_PORT=<udp port of fake public resolver> */
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <netdb.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include "hl_dns.h"
#include "hl_net.h"

int hl_test_dns_port = 53;
static struct addrinfo s_ai;
static struct sockaddr_in s_sa;
int fake_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    (void)node; (void)service; (void)hints;
    const char *a = getenv("SYS_ANSWER");
    if (!a || !strcmp(a, "fail")) return EAI_NONAME;
    memset(&s_ai, 0, sizeof s_ai); memset(&s_sa, 0, sizeof s_sa);
    s_sa.sin_family = AF_INET; inet_aton(a, &s_sa.sin_addr);
    s_ai.ai_family = AF_INET; s_ai.ai_addr = (struct sockaddr *)&s_sa; s_ai.ai_addrlen = sizeof s_sa;
    *res = &s_ai; return 0;
}
void fake_freeaddrinfo(struct addrinfo *res) { (void)res; }

static int fails;
#define CHECK(c, msg) do { if (c) printf("PASS %s\n", msg); else { printf("FAIL %s\n", msg); fails++; } } while (0)

static int dns_unit(void) {
    uint8_t q[300];
    int n = hl_dns_build_query(q, sizeof q, 0x1234, "api.muse.ai");
    static const uint8_t want[] = {0x12,0x34,0x01,0x00,0,1,0,0,0,0,0,0, 3,'a','p','i',4,'m','u','s','e',2,'a','i',0, 0,1,0,1};
    CHECK(n == (int)sizeof want && !memcmp(q, want, sizeof want), "query bytes for api.muse.ai (RD, QD=1, A/IN)");
    CHECK(hl_dns_build_query(q, sizeof q, 1, "a..b") < 0, "empty label rejected");
    char lab[80]; memset(lab, 'x', 64); lab[64] = 0;
    CHECK(hl_dns_build_query(q, sizeof q, 1, lab) < 0, "64-byte label rejected");
    CHECK(hl_dns_build_query(q, 20, 1, "api.muse.ai") < 0, "small buffer rejected");
    CHECK(hl_dns_build_query(q, sizeof q, 1, "api.muse.ai.") == n, "trailing dot accepted, same length");
    /* response: question + CNAME (compressed) + two A records, as public resolvers answer for api.muse.ai */
    uint8_t r[200]; size_t o = 0;
    memcpy(r, want, sizeof want); o = sizeof want;
    r[2] = 0x81; r[3] = 0x80; r[7] = 3;               /* QR RD RA, AN=3 */
    uint8_t cname[] = {0xC0,12, 0,5, 0,1, 0,0,0,60, 0,7, 4,'s','t','a','r',0xC0,16}; /* rdata = 1+4+2 */
    memcpy(r + o, cname, sizeof cname); o += sizeof cname;
    uint8_t a1[] = {0xC0,(uint8_t)(sizeof want), 0,1, 0,1, 0,0,0,60, 0,4, 57,144,152,141};
    uint8_t a2[] = {0xC0,(uint8_t)(sizeof want), 0,1, 0,1, 0,0,0,60, 0,4, 57,144,153,141};
    memcpy(r + o, a1, sizeof a1); o += sizeof a1; memcpy(r + o, a2, sizeof a2); o += sizeof a2;
    uint32_t ips[4];
    int k = hl_dns_parse_a(r, o, 0x1234, ips, 4);
    struct in_addr x; x.s_addr = k > 0 ? ips[0] : 0;
    CHECK(k == 2 && !strcmp(inet_ntoa(x), "57.144.152.141"), "CNAME + 2 A records parsed (compressed names)");
    CHECK(hl_dns_parse_a(r, o, 0x1234, ips, 1) == 1, "max respected");
    CHECK(hl_dns_parse_a(r, o, 0x4321, ips, 4) < 0, "wrong id rejected");
    CHECK(hl_dns_parse_a(r, o - 3, 0x1234, ips, 4) < 0, "truncated message rejected");
    uint8_t e[200]; memcpy(e, r, o);
    e[3] = 0x83; CHECK(hl_dns_parse_a(e, o, 0x1234, ips, 4) < 0, "NXDOMAIN rejected");
    memcpy(e, r, o); e[2] = 0x83; CHECK(hl_dns_parse_a(e, o, 0x1234, ips, 4) < 0, "TC bit rejected");
    memcpy(e, r, o); e[2] = 0x01; CHECK(hl_dns_parse_a(e, o, 0x1234, ips, 4) < 0, "query (QR=0) rejected");
    memcpy(e, r, o); e[o - 5] = 0x40; CHECK(hl_dns_parse_a(e, o, 0x1234, ips, 4) < 0, "rdlength past end rejected");
    memcpy(e, r, o); e[7] = 0; CHECK(hl_dns_parse_a(e, o, 0x1234, ips, 4) == 0, "no answers -> 0");
    srand(7); int crashes_avoided = 0;
    for (int it = 0; it < 200000; it++) {         /* robustness: random mutations must never read out of bounds */
        memcpy(e, r, o); size_t L = (size_t)(rand() % (int)o) + 1;
        for (int m = 0; m < 1 + rand() % 6; m++) e[rand() % (int)L] = (uint8_t)rand();
        int rr = hl_dns_parse_a(e, L, 0x1234, ips, 4); crashes_avoided += rr <= 4;
    }
    CHECK(crashes_avoided == 200000, "200k random mutations parsed without OOB (ASan) and count <= max");
    return fails;
}

int main(int argc, char **argv) {
    const char *p = getenv("HL_DNS_PORT"); if (p) hl_test_dns_port = atoi(p);
    if (argc >= 2 && !strcmp(argv[1], "dns-unit")) return dns_unit() ? 1 : 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        char ip[16] = "";
        int fd = hl_net_connect(argv[i], atoi(argv[i + 1]), 8000, ip);
        if (fd >= 0) { printf("OK %s\n", ip); close(fd); } else printf("FAIL\n");
        fflush(stdout);
    }
    return 0;
}
