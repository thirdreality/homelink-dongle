/* HomeLink-616: platform layer under hl_wifi_mgr.c. The firmware build implements it on the Bouffalo wl80211
 * wifi_mgmr API (port/hl_wifi_bl.c); host tests implement it with a scripted fake (tests_host/fake_wifi_plat.c).
 * Keeping this seam small is what lets the wifi_mgr logic (dedup, caches, retry/backoff, scan/connect
 * arbitration) be tested on the host. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t auth;          /* 0 = open, non-zero = secured (BL WIFI_EVENT_BEACON_IND_AUTH_*) */
} hl_wifi_ap_t;

typedef enum {
    HL_WIFI_EV_CONNECTED = 1,    /* associated (no IP yet) */
    HL_WIFI_EV_DISCONNECTED,     /* reason: 802.11 reason / SDK status, informational */
    HL_WIFI_EV_GOT_IP,
    HL_WIFI_EV_SCAN_DONE,
} hl_wifi_event_t;

/* Called by the platform from its event context. Must not block. */
typedef void (*hl_wifi_event_cb_t)(hl_wifi_event_t ev, uint16_t reason);

typedef struct {
    const char *ssid;
    const char *password;    /* may be "" */
    const uint8_t *bssid;    /* NULL = any */
    uint8_t channel;         /* 0 = all channels */
} hl_wifi_connect_req_t;

int hl_wifi_plat_init(hl_wifi_event_cb_t cb);
/* channel 0 = all; ssid NULL = broadcast probe. Async: completion via HL_WIFI_EV_SCAN_DONE. 0 = started. */
int hl_wifi_plat_scan_start(uint8_t channel, const char *ssid);
/* Copy up to max results, strongest first. Returns count. */
int hl_wifi_plat_scan_results(hl_wifi_ap_t *out, int max);
void hl_wifi_plat_scan_clear(void);
/* Async: completion via CONNECTED / GOT_IP or DISCONNECTED. 0 = started. */
int hl_wifi_plat_connect(const hl_wifi_connect_req_t *req);
int hl_wifi_plat_disconnect(void);
bool hl_wifi_plat_get_channel(uint8_t *channel);
/* SYNC 14aa2e13 (#469): the access point currently associated with (BSSID, last RSSI, primary channel).
 * Task context only (it may talk to the Wi-Fi task); false when not associated or any part is unavailable. */
bool hl_wifi_plat_get_ap(uint8_t bssid[6], int8_t *rssi, uint8_t *channel);
bool hl_wifi_plat_get_mac(uint8_t mac[6]);
void *hl_wifi_plat_netif(void);   /* lwIP struct netif* of the STA, or NULL */

#ifdef __cplusplus
}
#endif
