/* HomeLink-616: hl_wifi_plat on the Bouffalo wl80211 wifi_mgmr API (firmware build only).
 * Facts used (read from SDK source, components/wireless/wl80211):
 *  - wifi_mgmr_sta_connect() is async; events EV_WIFI CODE_WIFI_ON_CONNECTED / _GOT_IP(value 1 = has IP) /
 *    _DISCONNECT / _SCAN_DONE are posted through async_event; several filters per type are allowed;
 *  - the async_event loop runs from the timer task inside vTaskSuspendAll() (homelink_app/main.c), so the
 *    callback below only forwards to hl_wifi_mgr's non-blocking handler;
 *  - scan results live in an SDK red-black tree; wifi_mgmr_sta_scanlist_dump() copies them RSSI-descending;
 *    wifi_mgmr_sta_scanlist_free() empties it (nothing else clears it between scans);
 *  - bssid_str must be "XX:XX:XX:XX:XX:XX" (wifi_mgmr_mac_str_to_addr); freq1 0 = scan all channels;
 *  - GOT_IP sets the STA netif as lwIP netif_default (lwip.c ip_got_cb). */
#include "hl_wifi_plat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "async_event.h"
#include "wifi_mgmr.h"
#include "wl80211.h"
#include "lwip/netif.h"

static hl_wifi_event_cb_t s_cb;

static void ev_filter(async_input_event_t ev, void *priv) {
    (void)priv;
    if (!s_cb) return;
    switch (ev->code) {
        case CODE_WIFI_ON_CONNECTED:
            s_cb(HL_WIFI_EV_CONNECTED, 0);
            break;
        case CODE_WIFI_ON_GOT_IP:
            if (ev->value) s_cb(HL_WIFI_EV_GOT_IP, 0);   /* value 0 = DHCP finished without an address */
            break;
        case CODE_WIFI_ON_DISCONNECT:
            s_cb(HL_WIFI_EV_DISCONNECTED, wifi_mgmr_sta_info_reason_code_get());
            break;
        case CODE_WIFI_ON_SCAN_DONE:
            s_cb(HL_WIFI_EV_SCAN_DONE, 0);
            break;
        default:
            break;
    }
}

int hl_wifi_plat_init(hl_wifi_event_cb_t cb) {
    s_cb = cb;
    /* The SDK's own autoconnect reconnects immediately with no backoff; hl_wifi_mgr owns reconnect policy. */
    wifi_mgmr_sta_autoconnect_disable();
    if (async_register_event_filter(EV_WIFI, ev_filter, NULL) != 0) return -1;
    char cc[] = "US";   /* same regulatory setting as upstream wifi_mgr_init (ch 1-13 manual policy -> US here) */
    wifi_mgmr_set_country_code(cc);
    wifi_mgmr_sta_ps_exit();   /* upstream: esp_wifi_set_ps(WIFI_PS_NONE) */
    return 0;
}

int hl_wifi_plat_scan_start(uint8_t channel, const char *ssid) {
    wifi_mgmr_scan_params_t p;
    memset(&p, 0, sizeof(p));
    if (channel) {
        p.channels_cnt = 1;
        p.channels[0] = channel;
    }
    if (ssid && ssid[0]) {
        size_t n = strnlen(ssid, MGMR_SSID_LEN);
        p.ssid_length = (uint8_t)n;
        memcpy(p.ssid_array, ssid, n);
    }
    return wifi_mgmr_sta_scan(&p) == 0 ? 0 : -1;
}

int hl_wifi_plat_scan_results(hl_wifi_ap_t *out, int max) {
    if (!out || max <= 0) return 0;
    wifi_mgmr_scan_item_t *items = calloc((size_t)max, sizeof(*items));
    if (!items) return 0;
    int n = (int)wifi_mgmr_sta_scanlist_dump(items, (uint32_t)max);   /* RSSI-descending */
    for (int i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        int len = items[i].ssid_len;
        if (len < 0) len = 0;
        if (len > 32) len = 32;
        memcpy(out[i].ssid, items[i].ssid, (size_t)len);
        memcpy(out[i].bssid, items[i].bssid, 6);
        out[i].rssi = items[i].rssi;
        out[i].channel = items[i].channel;
        out[i].auth = (items[i].auth == WIFI_EVENT_BEACON_IND_AUTH_OPEN) ? 0 : items[i].auth;
    }
    free(items);
    return n;
}

void hl_wifi_plat_scan_clear(void) { wifi_mgmr_sta_scanlist_free(); }

int hl_wifi_plat_connect(const hl_wifi_connect_req_t *req) {
    if (!req || !req->ssid) return -1;
    wifi_mgmr_sta_connect_params_t p;
    memset(&p, 0, sizeof(p));
    memcpy(p.ssid, req->ssid, strnlen(req->ssid, MGMR_SSID_LEN));
    if (req->password) memcpy(p.key, req->password, strnlen(req->password, MGMR_KEY_LEN));
    if (req->bssid) {
        snprintf(p.bssid_str, sizeof(p.bssid_str), "%02X:%02X:%02X:%02X:%02X:%02X", req->bssid[0], req->bssid[1],
                 req->bssid[2], req->bssid[3], req->bssid[4], req->bssid[5]);
    }
    if (req->channel) {
        int f = wl80211_channel_to_freq(req->channel);
        if (f > 0) p.freq1 = (uint16_t)f;
    }
    p.pmf_cfg = WL80211_MFP_OPTIONAL;   /* upstream: pmf_cfg.capable = true */
    p.use_dhcp = 1;
    int r = wifi_mgmr_sta_connect(&p);
    memset(p.key, 0, sizeof(p.key));
    return r == 0 ? 0 : -1;
}

int hl_wifi_plat_disconnect(void) { return wifi_mgmr_sta_disconnect(); }

bool hl_wifi_plat_get_channel(uint8_t *channel) { return wifi_mgmr_sta_channel_get(channel) == 0; }

/* SYNC 14aa2e13 (#469). wifi_mgmr_sta_get_bssid / _rssi_get / _channel_get are the SDK's own getters
 * (wl80211/wifi_mgmr.c); rssi_get goes through wl80211_cntrl(), so this is called from tasks only, never from the
 * event filter above. Not run on a board. */
bool hl_wifi_plat_get_ap(uint8_t bssid[6], int8_t *rssi, uint8_t *channel) {
    int r = 0;
    if (wifi_mgmr_sta_get_bssid(bssid) != 0) return false;
    if (wifi_mgmr_sta_rssi_get(&r) != 0) return false;
    if (wifi_mgmr_sta_channel_get(channel) != 0) return false;
    if (r > 0) r = 0;
    if (r < -127) r = -127;
    *rssi = (int8_t)r;
    return true;
}

bool hl_wifi_plat_get_mac(uint8_t mac[6]) { return wifi_mgmr_sta_mac_get(mac) == 0; }

void *hl_wifi_plat_netif(void) { return wifi_mgmr_sta_state_get() ? (void *)netif_default : NULL; }
