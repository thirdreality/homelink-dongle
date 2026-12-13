/*
 * HomeLink-616 P4.2 shell: drive the ported Muse ble_server (port/hl_ble_server.c) from the UART.
 *   hl_ble on        ble_server_start(identity_ble_name()) + ble_server_begin_advertising()
 *   hl_ble status    started/synced/advertising/connected, own address, heap
 *   hl_ble adv       ble_server_begin_advertising()
 *   hl_ble stop      ble_server_stop_advertising(false)
 *   hl_ble disc      ble_server_disconnect_client()
 *   hl_ble off       ble_server_power_off()   (stack quiesced; `hl_ble on` resumes)
 *   hl_ble send <s>  ble_server_send_status(s)   (only allowlisted plaintext statuses go out)
 *   hl_ble chunk <n> ble_server_send_chunked(<n bytes>)  (TX framing test)
 * BLE still starts only on `hl_ble on`; P1-P3 behaviour is unchanged otherwise.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "shell.h"
#include "mm.h"

#include "ble_server.h"
#include "hl_ble_server_ext.h"
#include "config_store.h"
#include "identity.h"

static size_t heap_free(void) { return kfree_size(0); }

/* P5.1: the callbacks are the ported upstream app.c setup logic (port/hl_link_app.c). */
extern const ble_callbacks_t *hl_link_app_callbacks(void);
extern void hl_link_app_init(void);


static void print_status(void) {
    uint8_t a[6];
    bool have = ble_server_own_address(a);
    printf("[p4] started=%d synced=%d advertising=%d connected=%d subscribed=%d mtu=%u setup_complete=%d "
           "name=%s heap=%u\r\n",
           ble_server_is_started(), ble_server_is_synced(), ble_server_is_advertising(), ble_server_has_connection(),
           hl_ble_server_subscribed(), hl_ble_server_mtu(), config_setup_complete(), identity_ble_name(),
           (unsigned)heap_free());
    if (have)
        printf("[p4] BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x\r\n", a[5], a[4], a[3], a[2], a[1], a[0]);
}

/* P4.4 coexistence load: back-to-back raw notifications on TX for <sec> seconds, as fast as the stack takes them
 * (no 50 ms pacing). A refused notify (stack TX buffers full) is retried after 2 ms. Runs in its own task
 * ("hl_flood", prio 5) so the shell stays free to start `iperf` at the same time; prints a summary at the end. */
typedef struct {
    int sec;
    int len;
} flood_args_t;
static volatile bool s_flood_running;

static void flood_task(void *arg) {
    flood_args_t a = *(flood_args_t *)arg;
    free(arg);
    static uint8_t pkt[244];
    for (int i = 0; i < a.len; i++) pkt[i] = (uint8_t)i;
    size_t h0 = heap_free();
    TickType_t t0 = xTaskGetTickCount(), end = t0 + pdMS_TO_TICKS(a.sec * 1000);
    uint32_t sent = 0, busy = 0;
    while ((int32_t)(xTaskGetTickCount() - end) < 0 && hl_ble_server_subscribed()) {
        pkt[0] = (uint8_t)sent;
        if (hl_ble_server_notify_raw(pkt, (size_t)a.len)) {
            sent++;
        } else {
            busy++;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    unsigned ms = (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
    printf("[p4] flood %u ms: %lu notifications x %d B = %lu B (%lu kbit/s), busy-retries %lu, heap %u -> %u%s\r\n",
           ms, (unsigned long)sent, a.len, (unsigned long)(sent * (uint32_t)a.len),
           ms ? (unsigned long)(sent * (uint32_t)a.len * 8u / ms) : 0ul, (unsigned long)busy, (unsigned)h0,
           (unsigned)heap_free(), hl_ble_server_subscribed() ? "" : " (client went away)");
    s_flood_running = false;
    vTaskDelete(NULL);
}

static void cmd_flood(int sec, int len) {
    if (sec < 1 || sec > 120) {
        printf("[p4] flood seconds must be 1..120\r\n");
        return;
    }
    if (s_flood_running) {
        printf("[p4] flood already running\r\n");
        return;
    }
    if (!hl_ble_server_subscribed()) {
        printf("[p4] NOT SENT: no client subscribed to TX notifications (connected=%d)\r\n",
               ble_server_has_connection());
        return;
    }
    int max = (int)hl_ble_server_mtu() - 3;
    if (len <= 0 || len > max) len = max;
    if (len > 244) len = 244;
    if (len < 1) {
        printf("[p4] mtu too small\r\n");
        return;
    }
    flood_args_t *a = malloc(sizeof *a);
    if (!a) {
        printf("[p4] no memory\r\n");
        return;
    }
    a->sec = sec;
    a->len = len;
    s_flood_running = true;
    if (xTaskCreate(flood_task, "hl_flood", 512, a, 5, NULL) != pdPASS) {
        s_flood_running = false;
        free(a);
        printf("[p4] flood task create failed\r\n");
        return;
    }
    printf("[p4] flood started in background: %d s, %d B per notification\r\n", sec, len);
}

static void cmd_on(void) {
    if (ble_server_is_started()) {
        printf("[p4] already started\r\n");
        print_status();
        return;
    }
    hl_link_app_init(); /* idempotent: identity, config store, link_pairing_init (+SDK token), SW1 watcher */
    size_t h0 = heap_free();
    TickType_t t0 = xTaskGetTickCount();
    ble_server_start(identity_ble_name(), hl_link_app_callbacks());
    for (int i = 0; i < 300 && !ble_server_is_synced(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    unsigned ms = (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
    if (!ble_server_is_synced()) {
        printf("[p4] BLE did not sync within %u ms (started=%d)\r\n", ms, ble_server_is_started());
        return;
    }
    ble_server_begin_advertising();
    vTaskDelay(pdMS_TO_TICKS(50));
    printf("[p4] ble_server up in %u ms; heap %u -> %u (used %d B)\r\n", ms, (unsigned)h0, (unsigned)heap_free(),
           (int)h0 - (int)heap_free());
    print_status();
}

static int hl_ble_cmd(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: hl_ble on | status | adv | stop | disc | off | send <status> | chunk <n> | setup 0|1 "
               "| flood <sec> [len]\r\n");
        return 0;
    }
    const char *c = argv[1];
    if (!strcmp(c, "on")) {
        cmd_on();
    } else if (!strcmp(c, "status")) {
        print_status();
    } else if (!strcmp(c, "adv")) {
        ble_server_begin_advertising();
        vTaskDelay(pdMS_TO_TICKS(20));
        print_status();
    } else if (!strcmp(c, "stop")) {
        ble_server_stop_advertising(false);
        print_status();
    } else if (!strcmp(c, "disc")) {
        ble_server_disconnect_client();
        printf("[p4] disconnect requested\r\n");
    } else if (!strcmp(c, "off")) {
        bool ok = ble_server_power_off();
        printf("[p4] power_off -> %d\r\n", ok);
        print_status();
    } else if (!strcmp(c, "send") && argc >= 3) {
        ble_server_send_status(argv[2]);
        printf("[p4] send_status(%s) done (see link.ble log for sent/suppressed)\r\n", argv[2]);
    } else if (!strcmp(c, "chunk") && argc >= 3) {
        int n = atoi(argv[2]);
        if (n < 1 || n > 4000) {
            printf("[p4] n must be 1..4000\r\n");
            return 0;
        }
        if (!hl_ble_server_subscribed()) {
            printf("[p4] NOT SENT: no client subscribed to TX notifications (connected=%d)\r\n",
                   ble_server_has_connection());
            return 0;
        }
        char *buf = malloc((size_t)n + 1);
        if (!buf) {
            printf("[p4] no memory\r\n");
            return 0;
        }
        for (int i = 0; i < n; i++) buf[i] = (char)('A' + i % 26);
        buf[n] = '\0';
        TickType_t t0 = xTaskGetTickCount();
        ble_server_send_chunked(buf);
        printf("[p4] send_chunked %d bytes took %u ms (mtu %u)\r\n", n,
               (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS), hl_ble_server_mtu());
        free(buf);
    } else if (!strcmp(c, "setup") && argc >= 3) {
        /* P4.3: emulate setup done / not done (upstream: no setup advertising after setup completes).
         * config_store_init() is idempotent; upstream app.c runs it at boot, the P4 shell did not (2026-10-29 board
         * run: ESP_ERR_NVS_NOT_INITIALIZED until p2_test had run). */
        config_store_init();
        bool ok = atoi(argv[2]) ? config_mark_setup_complete() : config_clear_setup_complete();
        printf("[p4] setup_complete <- %s: %s\r\n", argv[2], ok ? "ok" : "FAILED");
        print_status();
    } else if (!strcmp(c, "flood") && argc >= 3) {
        cmd_flood(atoi(argv[2]), argc >= 4 ? atoi(argv[3]) : 0);
    } else {
        printf("[p4] unknown/short command\r\n");
    }
    return 0;
}
SHELL_CMD_EXPORT_ALIAS(hl_ble_cmd, hl_ble, hl_ble on|status|adv|stop|disc|off|send|chunk|setup 0/1|flood <s> [len]);
