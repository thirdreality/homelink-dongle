/* HomeLink P3 on-target test commands for the Muse wifi_mgr.h port (port/hl_wifi_mgr.c + port/hl_wifi_bl.c).
 *   hl_wifi scan [ch]           blocking scan, deduped list + timing
 *   hl_wifi connect <ssid> [pw] blocking connect (20 s), timing, IP/channel
 *   hl_wifi status              connected / joining / channel / backoff state
 *   hl_wifi disc                disconnect (suppresses auto-reconnect)
 *   hl_wifi hint <ssid> <ch>    seed channel hint
 *   hl_wifi bg                  start a background scan in its own task (to test scan/connect arbitration)
 * The password is only passed through to the SDK; it is never printed or stored by this command. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "shell.h"

#include "wifi_mgr.h"
#include "wifi_mgmr.h"

void hl_wifi_mgr_debug(int *retry, int *backoff_ms, bool *keep, bool *connecting);

static void print_ip(void) {
    uint32_t ip = 0, mask = 0, gw = 0, dns = 0;
    wifi_mgmr_sta_ip_get(&ip, &mask, &gw, &dns);
    printf("[p3]   ip %lu.%lu.%lu.%lu gw %lu.%lu.%lu.%lu\r\n", (unsigned long)(ip & 0xff),
           (unsigned long)((ip >> 8) & 0xff), (unsigned long)((ip >> 16) & 0xff), (unsigned long)(ip >> 24),
           (unsigned long)(gw & 0xff), (unsigned long)((gw >> 8) & 0xff), (unsigned long)((gw >> 16) & 0xff),
           (unsigned long)(gw >> 24));
}

static void do_scan(uint8_t ch) {
    wifi_scan_entry_t *e = calloc(25, sizeof(*e));
    if (!e) { printf("[p3] no mem\r\n"); return; }
    TickType_t t0 = xTaskGetTickCount();
    int n = wifi_mgr_scan(e, 25, ch, NULL);
    unsigned ms = (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
    printf("[p3] scan ch=%u -> %d unique SSIDs in %u ms\r\n", ch, n, ms);
    for (int i = 0; i < n; i++) {
        printf("[p3]   %2d %4d dBm %-6s %s\r\n", i, e[i].rssi, e[i].auth_mode ? "secure" : "open", e[i].ssid);
    }
    free(e);
}

static void bg_scan_task(void *arg) {
    (void)arg;
    TickType_t t0 = xTaskGetTickCount();
    int n = wifi_mgr_scan_and_merge_cache();
    printf("[p3] bg scan done: %d cached, %u ms\r\n", n,
           (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    vTaskDelete(NULL);
}

static int hl_wifi_cmd(int argc, char **argv) {
    wifi_mgr_init();
    if (argc < 2) {
        printf("usage: hl_wifi scan [ch] | connect <ssid> [pw] | status | disc | hint <ssid> <ch> | bg\r\n");
        return 0;
    }
    if (!strcmp(argv[1], "scan")) {
        do_scan(argc > 2 ? (uint8_t)atoi(argv[2]) : 0);
    } else if (!strcmp(argv[1], "connect") && argc >= 3) {
        const char *pw = argc >= 4 ? argv[3] : "";
        printf("[p3] connect '%s' (pw %s)\r\n", argv[2], pw[0] ? "set" : "none");
        TickType_t t0 = xTaskGetTickCount();
        /* SYNC 093f5309: the kind of network is part of the join now */
        bool ok = wifi_mgr_connect(argv[2], pw, pw[0] ? WIFI_KNOWN_AUTH_PSK : WIFI_KNOWN_AUTH_OPEN, 20000);
        unsigned ms = (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
        int retry, backoff; bool keep, connecting;
        hl_wifi_mgr_debug(&retry, &backoff, &keep, &connecting);
        printf("[p3] connect %s in %u ms (retries %d)\r\n", ok ? "OK" : "FAILED", ms, retry);
        if (ok) {
            uint8_t ch = 0;
            if (wifi_mgr_get_connected_channel(&ch)) printf("[p3]   channel %u\r\n", ch);
            int rssi = 0;
            if (wifi_mgmr_sta_rssi_get(&rssi) == 0) printf("[p3]   rssi %d\r\n", rssi);
            print_ip();
        }
    } else if (!strcmp(argv[1], "status")) {
        int retry, backoff; bool keep, connecting;
        hl_wifi_mgr_debug(&retry, &backoff, &keep, &connecting);
        char j[33] = {0};
        bool joining = wifi_mgr_joining(j, sizeof j);
        printf("[p3] connected=%d joining=%d%s%s keep=%d next_backoff=%d ms retry=%d netif=%p\r\n",
               wifi_mgr_is_connected(), joining, joining ? " ssid=" : "", joining ? j : "", keep, backoff, retry,
               (void *)wifi_mgr_get_netif());
        uint8_t ch = 0;
        if (wifi_mgr_get_connected_channel(&ch)) printf("[p3]   channel %u\r\n", ch);
        if (wifi_mgr_is_connected()) print_ip();
        wifi_scan_entry_t c[25];
        int n = wifi_mgr_get_cached_scan(c, 25);
        printf("[p3]   cached scan: %d entries\r\n", n);
    } else if (!strcmp(argv[1], "disc")) {
        wifi_mgr_disconnect();
        printf("[p3] disconnected (auto-reconnect off)\r\n");
    } else if (!strcmp(argv[1], "hint") && argc >= 4) {
        bool ok = wifi_mgr_seed_channel_hint(argv[2], (uint8_t)atoi(argv[3]));
        printf("[p3] hint %s ch %s -> %s\r\n", argv[2], argv[3], ok ? "OK" : "rejected");
    } else if (!strcmp(argv[1], "bg")) {
        if (xTaskCreate(bg_scan_task, "p3_bg", 1024, NULL, 10, NULL) != pdPASS) printf("[p3] task create failed\r\n");
        else printf("[p3] background scan started\r\n");
    } else {
        printf("[p3] unknown/short command\r\n");
    }
    return 0;
}
SHELL_CMD_EXPORT_ALIAS(hl_wifi_cmd, hl_wifi, HomeLink P3 wifi_mgr test: scan|connect|status|disc|hint|bg);
