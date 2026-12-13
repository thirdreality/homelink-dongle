/* HomeLink-616: TCP connect for cloud hosts that survives a bad DHCP DNS.
 * Seen on two bench routers: the DHCP DNS sometimes answers api.muse.ai / hatch.metaaivm.com with an address that
 * never accepts the connection (31.13.92.37), while public resolvers answer reachable ones (57.144.x.x).
 * Strategy per connect:
 *   1. the address that last worked for this host (small cache, lost on reboot)
 *   2. the system resolver (DHCP DNS), as any device would
 *   3. if those did not connect: ask public resolvers directly over UDP (hl_dns codec) and try their answers
 * Each address gets a bounded connect attempt, so a dead first answer costs seconds, not the whole budget.
 * Certificates are still verified by the TLS layer, so a wrong address cannot impersonate the host. */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns a connected, BLOCKING TCP socket with SO_RCVTIMEO/SO_SNDTIMEO = timeout_ms, or -1.
 * timeout_ms bounds the whole call (all attempts). ip_out (>= 16 bytes, may be NULL) gets the address used. */
int hl_net_connect(const char *host, int port, int timeout_ms, char *ip_out);

/* Resolve only, same order as hl_net_connect without connecting (diagnostics). Returns count, fills ips[]
 * (network byte order) and, for each, a short source tag ("cache", "system", "8.8.8.8", ...). */
int hl_net_resolve_all(const char *host, unsigned *ips, const char **src, int max);

#ifdef __cplusplus
}
#endif
