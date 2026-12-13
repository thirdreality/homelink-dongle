/* NO_SYS stand-in for lwip/netifapi.h: the calls run inline (the target runs them on tcpip_thread). */
#pragma once
#include "lwip/netif.h"
typedef void (*netifapi_void_fn)(struct netif *netif);
typedef err_t (*netifapi_errt_fn)(struct netif *netif);
static inline err_t netifapi_netif_add(struct netif *n, const ip4_addr_t *ip, const ip4_addr_t *mask,
                                       const ip4_addr_t *gw, void *state, netif_init_fn init, netif_input_fn input) {
    return netif_add(n, ip, mask, gw, state, init, input) ? ERR_OK : ERR_IF;
}
static inline err_t netifapi_netif_common(struct netif *n, netifapi_void_fn v, netifapi_errt_fn e) {
    if (v) { v(n); return ERR_OK; }
    return e(n);
}
#define netifapi_netif_set_up(n)        netifapi_netif_common(n, netif_set_up, NULL)
#define netifapi_netif_set_link_up(n)   netifapi_netif_common(n, netif_set_link_up, NULL)
#define netifapi_netif_set_link_down(n) netifapi_netif_common(n, netif_set_link_down, NULL)
