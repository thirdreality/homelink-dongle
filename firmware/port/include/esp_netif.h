/* HomeLink-616 ESP-IDF shim: esp_netif_t is lwIP's struct netif on this platform. Most callers use it as an opaque
 * handle (wifi_mgr.h). P7.3: muse/net_discovery.c also reads the address and the lwIP netif; it is compiled with
 * -DHL_ESP_NETIF_FULL, which adds the small part of the esp_netif API it uses (needs the lwIP headers). */
#pragma once

struct netif;
typedef struct netif esp_netif_t;

#ifdef HL_ESP_NETIF_FULL
#include <stdint.h>
#include "esp_err.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"

typedef struct { uint32_t addr; } esp_ip4_addr_t; /* network byte order, like ip4_addr_t */
typedef struct {
    esp_ip4_addr_t ip, netmask, gw;
} esp_netif_ip_info_t;

static inline esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *info) {
    if (!n || !info) return ESP_FAIL;
    info->ip.addr = ip4_addr_get_u32(netif_ip4_addr(n));
    info->netmask.addr = ip4_addr_get_u32(netif_ip4_netmask(n));
    info->gw.addr = ip4_addr_get_u32(netif_ip4_gw(n));
    return ESP_OK;
}
static inline struct netif *esp_netif_get_netif_impl(esp_netif_t *n) { return n; }

/* ESP-IDF's printf helpers; work on both esp_ip4_addr_t* and lwIP ip4_addr_t* (both have a u32 `addr`). */
#ifndef IPSTR
#define IPSTR "%d.%d.%d.%d"
#define IP2STR(a) (int)((const uint8_t *)&(a)->addr)[0], (int)((const uint8_t *)&(a)->addr)[1], \
                  (int)((const uint8_t *)&(a)->addr)[2], (int)((const uint8_t *)&(a)->addr)[3]
#endif
#endif /* HL_ESP_NETIF_FULL */
