/* HomeLink-616 P7.2: force-included (-include) for muse/tunnel_netif.c (= upstream + muse/patches/0002).
 * Bridges what differs between ESP-IDF's lwIP/FreeRTOS and the Bouffalo SDK's without touching the file further:
 *
 * 1. NAPT API. ESP-IDF: ip_napt_enable_netif(netif, on) -> 1 on success. SDK: ip_napt_enable_no(netif num, on).
 *    Upstream calls it between LOCK_TCPIP_CORE()/UNLOCK_TCPIP_CORE(). That lock is real here too
 *    (LWIP_TCPIP_CORE_LOCKING defaults to 1 and lwipopts_user.h does not turn it off) and it is required:
 *    ip_napt_init() publishes ip_napt_max before it allocates the tables and arms a lwIP timer. Refuse to build
 *    if the lock ever becomes a no-op.
 * 2. xTaskCreate stack is bytes in ESP-IDF, words in FreeRTOS: hl_idf_task_bytes.h (also routes it via the heap
 *    guard, like the other upstream tasks).
 */
#pragma once
#include "lwip/opt.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "lwip/lwip_napt.h"
#include "hl_idf_task_bytes.h"

#if !IP_FORWARD || !IP_NAPT
#error "tunnel_netif.c needs IP_FORWARD and IP_NAPT (lwipopts_user.h: CONFIG_PSRAM or CONFIG_HL_TUNDBG)"
#endif
#if !LWIP_TCPIP_CORE_LOCKING && !NO_SYS
#error "tunnel_netif.c enables NAPT under LOCK_TCPIP_CORE(); with core locking off that call must move to tcpip_thread"
#endif

static inline int ip_napt_enable_netif(struct netif *n, int enable) {
    ip_napt_enable_no(n->num, enable);
    return n->napt == (enable ? 1 : 0) ? 1 : 0;
}

/* 3. PSRAM build (B1): tunnel_netif.c gets upstream's PSRAM profile (128-slot TX queue, slots in PSRAM) from
 *    CONFIG_SPIRAM in sdkconfig.h plus the heap_caps shim in hl_esp_port.c; nothing is needed here. First B1 round
 *    without it: the tunnel took 28.6 KB of OCRAM and dropped on `tx pool empty` exactly as on A2. */

/* 4. SYNC 14aa2e13 (muse/tunnel_relay.c, also built with this header): lwIP 2.2 spells ip4_addr_cmp as ip4_addr_eq;
 *    the Bouffalo SDK lwIP only has the old name. */
#include "lwip/ip4_addr.h"
#ifndef ip4_addr_eq
#define ip4_addr_eq(a, b) ip4_addr_cmp((a), (b))
#endif
