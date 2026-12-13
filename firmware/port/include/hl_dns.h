/* HomeLink-616: minimal DNS A-record client codec (RFC 1035), used by port/hl_net.c to ask a specific public
 * resolver directly when the DHCP-provided DNS hands out an unreachable address (seen on two bench routers for
 * api.muse.ai / hatch.metaaivm.com). Pure functions: host-tested in tests_host/test_net_p53.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Builds a recursive A/IN query for `host` into buf. Returns its length, or -1 (bad name / buffer too small). */
int hl_dns_build_query(uint8_t *buf, size_t cap, uint16_t id, const char *host);

/* Parses a response to the query with this id. Stores up to max IPv4 addresses (network byte order, as in
 * struct in_addr.s_addr) from A/IN answers, following CNAME chains implicitly (any A record in the answer section
 * counts). Returns the number stored (0 = valid response without A records), or -1 if the message is malformed,
 * truncated, not a response, has the wrong id, or carries an error RCODE. */
int hl_dns_parse_a(const uint8_t *msg, size_t len, uint16_t id, uint32_t *ips, int max);

#ifdef __cplusplus
}
#endif
