/* HomeLink-616 implementation of Muse's wifi_mgr.h (upstream main/wifi_mgr.c is ESP-IDF specific and is not
 * compiled). Behaviour kept from upstream, see HOMELINK_P3_WIFI_DESIGN_20261028.md:
 *  - scan collapses per-BSSID records to one entry per SSID (strongest RSSI kept, secure if any BSSID secure,
 *    blank SSIDs dropped, RSSI-descending, capped at caller's buffer);
 *  - strongest-BSSID cache per SSID, entries missed by a later refresh are retained;
 *  - connect pre-empts scan (connect_pending), scan yields and returns -1;
 *  - channel hint: valid channels only, fast scan on that channel, BSSID NOT pinned;
 *  - first connect: up to MAX_INITIAL_RETRY retries then fail; after first success reconnect forever with
 *    exponential backoff 1 s .. 60 s, reset on GOT_IP; wifi_mgr_disconnect() suppresses reconnect.
 * Differences (platform): there is no public scan-abort on BL wl80211, so connect waits for a running scan to
 * finish (bounded by the caller's timeout). Event callbacks run in the async_event loop and never block. */
#include "wifi_mgr.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "event_groups.h"
#include "timers.h"
#include "hl_wifi_plat.h"

static const char *TAG = "link.wifi";

/* ESP-IDF gets BITn from esp_bit_defs.h; FreeRTOS proper does not define them. */
#ifndef BIT0
#define BIT0 (1u << 0)
#define BIT1 (1u << 1)
#define BIT2 (1u << 2)
#define BIT3 (1u << 3)
#endif
#define BIT_CONNECTED BIT0
#define BIT_FAIL      BIT1
#define BIT_GOT_IP    BIT2
#define BIT_SCAN_DONE BIT3

#define MAX_CACHED_SCANS 25
#define SCAN_MAX_RECORDS 40
#define MAX_INITIAL_RETRY        3
#define RECONNECT_BACKOFF_MIN_MS 1000
#define RECONNECT_BACKOFF_MAX_MS 60000
#define SCAN_TIMEOUT_MS          15000

static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_scan_mutex;
static SemaphoreHandle_t s_cache_mutex;
static TimerHandle_t s_reconnect_timer;
static bool s_inited;
static atomic_bool s_connecting = ATOMIC_VAR_INIT(false);     /* inside wifi_mgr_connect() join window */
static atomic_bool s_keep_connected = ATOMIC_VAR_INIT(false); /* had a successful association */
static atomic_bool s_connect_pending = ATOMIC_VAR_INIT(false);
static atomic_bool s_sta_idle = ATOMIC_VAR_INIT(true);        /* not joined or joining */
static atomic_bool s_scanning = ATOMIC_VAR_INIT(false);
static atomic_int s_retry = ATOMIC_VAR_INIT(0);
static atomic_int s_backoff_ms = ATOMIC_VAR_INIT(RECONNECT_BACKOFF_MIN_MS);
static char s_join_ssid[33];

/* What the event handler needs to re-issue a connect (initial retries and post-association reconnects). */
static struct {
    char ssid[33];
    char password[65];
    uint8_t bssid[6];
    bool bssid_set;
    uint8_t channel;
} s_target;

static wifi_scan_entry_t s_cache[MAX_CACHED_SCANS];
static int s_cache_count;

typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
} bssid_cache_entry_t;
static bssid_cache_entry_t s_bssid_cache[MAX_CACHED_SCANS];
static int s_bssid_cache_count;

static struct {
    char ssid[33];
    uint8_t channel;
} s_channel_hint;

static bool channel_hint_valid(uint8_t channel) {
    return (channel >= 1 && channel <= 13)
           || (channel >= 36 && channel <= 64 && channel % 4 == 0)
           || (channel >= 100 && channel <= 144 && channel % 4 == 0)
           || (channel >= 149 && channel <= 177 && (channel - 149) % 4 == 0);
}

static void issue_connect(void) {
    hl_wifi_connect_req_t req = {
        .ssid = s_target.ssid,
        .password = s_target.password,
        .bssid = s_target.bssid_set ? s_target.bssid : NULL,
        .channel = s_target.channel,
    };
    atomic_store(&s_sta_idle, false);
    if (hl_wifi_plat_connect(&req) != 0) {
        ESP_LOGW(TAG, "connect start failed");
        atomic_store(&s_sta_idle, true);
        if (atomic_load(&s_connecting)) xEventGroupSetBits(s_events, BIT_FAIL);
    }
}

/* Connect requests from the event handler (initial retries) and the reconnect timer are NOT issued in those
 * contexts: on BL both run in the timer-service task (the async_event loop even with the scheduler suspended),
 * and wifi_mgmr_sta_connect() mallocs and queues a message to the wifi task. They are queued to this worker,
 * the same way the SDK runs its own autoconnect from a separate task (wl80211 rtos_start_evt_task). */
#define CONNECT_REQ_RETRY     1
#define CONNECT_REQ_RECONNECT 2
static QueueHandle_t s_connect_q;

static void connect_worker(void *arg) {
    (void)arg;
    uint8_t kind;
    for (;;) {
        if (xQueueReceive(s_connect_q, &kind, portMAX_DELAY) != pdTRUE) continue;
        if (kind == CONNECT_REQ_RETRY) {
            if (!atomic_load(&s_connecting)) continue;      /* connect() already gave up */
        } else {
            if (!atomic_load(&s_keep_connected) || atomic_load(&s_connecting)) continue;
            /* A pinned BSSID may be what failed (AP moved / mesh node off): reconnect by SSID, all channels. */
            s_target.bssid_set = false;
            s_target.channel = 0;
        }
        issue_connect();
    }
}

static void post_connect(uint8_t kind) {
    if (xQueueSend(s_connect_q, &kind, 0) != pdTRUE) ESP_LOGW(TAG, "connect queue full");
}

static void reconnect_timer_cb(TimerHandle_t t) {
    (void)t;
    if (!atomic_load(&s_keep_connected)) return;    /* disconnected on purpose meanwhile */
    if (atomic_load(&s_scanning)) {
        /* BL's scan-result list is unlocked and a join scan feeds it: never start a join while our scan runs.
         * Retry shortly without growing the backoff. */
        xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(500), 0);
        return;
    }
    ESP_LOGI(TAG, "reconnect attempt (post-association)");
    post_connect(CONNECT_REQ_RECONNECT);
}

static void schedule_reconnect(void) {
    int ms = atomic_load(&s_backoff_ms);
    xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(ms), 0);   /* also starts the timer */
    ESP_LOGI(TAG, "reconnect scheduled in %dms", ms);
    ms *= 2;
    if (ms > RECONNECT_BACKOFF_MAX_MS) ms = RECONNECT_BACKOFF_MAX_MS;
    atomic_store(&s_backoff_ms, ms);
}

/* Runs in the platform's event context: never blocks. */
static void on_event(hl_wifi_event_t ev, uint16_t reason) {
    switch (ev) {
        case HL_WIFI_EV_CONNECTED:
            xEventGroupSetBits(s_events, BIT_CONNECTED);
            break;
        case HL_WIFI_EV_GOT_IP:
            ESP_LOGI(TAG, "got IP");
            atomic_store(&s_retry, 0);
            atomic_store(&s_keep_connected, true);
            atomic_store(&s_backoff_ms, RECONNECT_BACKOFF_MIN_MS);
            xEventGroupSetBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
            break;
        case HL_WIFI_EV_DISCONNECTED:
            ESP_LOGW(TAG, "disconnected reason=%u", (unsigned)reason);
            xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
            atomic_store(&s_sta_idle, true);
            if (atomic_load(&s_connecting)) {
                int r = atomic_load(&s_retry);
                if (r < MAX_INITIAL_RETRY) {
                    atomic_store(&s_retry, r + 1);
                    ESP_LOGI(TAG, "retry connect (%d/%d)", r + 1, MAX_INITIAL_RETRY);
                    atomic_store(&s_sta_idle, false);   /* joining again: keep scans out until it settles */
                    post_connect(CONNECT_REQ_RETRY);
                } else {
                    xEventGroupSetBits(s_events, BIT_FAIL);
                }
            } else if (atomic_load(&s_keep_connected)) {
                ESP_LOGW(TAG, "wifi disconnected post-association, scheduling reconnect");
                schedule_reconnect();
            }
            break;
        case HL_WIFI_EV_SCAN_DONE:
            xEventGroupSetBits(s_events, BIT_SCAN_DONE);
            break;
    }
}

void wifi_mgr_init(void) {
    if (s_inited) return;
    s_events = xEventGroupCreate();
    s_scan_mutex = xSemaphoreCreateMutex();
    s_cache_mutex = xSemaphoreCreateMutex();
    s_reconnect_timer = xTimerCreate("wifi_rcn", pdMS_TO_TICKS(RECONNECT_BACKOFF_MIN_MS), pdFALSE, NULL,
                                     reconnect_timer_cb);
    s_connect_q = xQueueCreate(4, sizeof(uint8_t));
    configASSERT(s_events && s_scan_mutex && s_cache_mutex && s_reconnect_timer && s_connect_q);
    /* 512 words: hl_wifi_plat_connect + wifi_mgmr_sta_connect keep ~0.4 KB of params on the stack; the SDK
     * runs the same call from a 256-word task. Priority below the wifi/timer tasks. */
    if (xTaskCreate(connect_worker, "wifi_conn", 512, NULL, 15, NULL) != pdPASS) {
        ESP_LOGE(TAG, "connect worker create failed");
        return;
    }
    if (hl_wifi_plat_init(on_event) != 0) {
        ESP_LOGE(TAG, "wifi platform init failed");
        return;
    }
    s_inited = true;
    uint8_t mac[6] = {0};
    if (hl_wifi_plat_get_mac(mac)) {
        ESP_LOGI(TAG, "WIFI STA MAC: %02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4],
                 mac[5]);
    }
}

esp_netif_t *wifi_mgr_get_netif(void) { return (esp_netif_t *)hl_wifi_plat_netif(); }

bool wifi_mgr_connect(const char *ssid, const char *password, int timeout_ms) {
    if (!s_inited) wifi_mgr_init();
    if (!s_inited || !ssid || !ssid[0] || strnlen(ssid, 33) > 32 || (password && strnlen(password, 65) > 64)) {
        return false;
    }
    TickType_t started = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    bool connected = false;

    atomic_store(&s_connecting, false);
    atomic_store(&s_keep_connected, false);
    xTimerStop(s_reconnect_timer, 0);
    /* Connect owns the radio. BL wl80211 has no public scan abort: flag the scan to yield, then wait for it. */
    atomic_store(&s_connect_pending, true);
    bool waited_scan = false;
    while (xSemaphoreTake(s_scan_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
        if (!waited_scan) {
            ESP_LOGI(TAG, "waiting for background scan to finish before connect");
            waited_scan = true;
        }
        if (xTaskGetTickCount() - started >= timeout_ticks) {
            ESP_LOGW(TAG, "wifi connect timed out waiting for radio");
            atomic_store(&s_connect_pending, false);
            return false;
        }
    }

    memset(&s_target, 0, sizeof(s_target));
    memcpy(s_target.ssid, ssid, strnlen(ssid, 32));
    if (password) memcpy(s_target.password, password, strnlen(password, 64));

    bool have_bssid = false;
    for (int i = 0; i < s_bssid_cache_count; i++) {
        if (strcmp(s_bssid_cache[i].ssid, ssid) == 0) {
            memcpy(s_target.bssid, s_bssid_cache[i].bssid, 6);
            s_target.bssid_set = true;
            s_target.channel = s_bssid_cache[i].channel;
            have_bssid = true;
            ESP_LOGI(TAG, "using cached BSSID %02x:%02x:%02x:%02x:%02x:%02x ch%d (rssi %d)", s_target.bssid[0],
                     s_target.bssid[1], s_target.bssid[2], s_target.bssid[3], s_target.bssid[4],
                     s_target.bssid[5], s_target.channel, s_bssid_cache[i].rssi);
            break;
        }
    }
    bool have_channel_hint = !have_bssid && s_channel_hint.channel != 0 && strcmp(s_channel_hint.ssid, ssid) == 0;
    if (have_channel_hint) {
        s_target.channel = s_channel_hint.channel;    /* BSSID deliberately not pinned */
        ESP_LOGI(TAG, "starting fast scan on saved channel %u", s_target.channel);
    }

    if (!atomic_load(&s_sta_idle)) {
        hl_wifi_plat_disconnect();
        for (int i = 0; i < 50 && !atomic_load(&s_sta_idle); i++) vTaskDelay(pdMS_TO_TICKS(10));
    }

    atomic_store(&s_retry, 0);
    atomic_store(&s_backoff_ms, RECONNECT_BACKOFF_MIN_MS);
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_FAIL | BIT_GOT_IP);
    taskENTER_CRITICAL();
    memcpy(s_join_ssid, s_target.ssid, sizeof(s_join_ssid));
    taskEXIT_CRITICAL();
    atomic_store(&s_connecting, true);
    issue_connect();

    TickType_t elapsed = xTaskGetTickCount() - started;
    TickType_t remaining = elapsed < timeout_ticks ? timeout_ticks - elapsed : 0;
    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_GOT_IP | BIT_FAIL, pdFALSE, pdFALSE, remaining);
    connected = (bits & BIT_GOT_IP) != 0;
    if (!connected && have_bssid) {
        s_bssid_cache_count = 0;   /* cached BSSID failed: next attempt scans */
    }
    if (!connected) {
        /* Stop the join so no late retry or association survives a reported failure. */
        atomic_store(&s_connecting, false);
        hl_wifi_plat_disconnect();
    }

    atomic_store(&s_connecting, false);
    taskENTER_CRITICAL();
    s_join_ssid[0] = '\0';
    taskEXIT_CRITICAL();
    atomic_store(&s_connect_pending, false);
    xSemaphoreGive(s_scan_mutex);
    return connected;
}

bool wifi_mgr_seed_channel_hint(const char *ssid, uint8_t channel) {
    if (!ssid || !channel_hint_valid(channel)) return false;
    size_t len = strnlen(ssid, sizeof(s_channel_hint.ssid));
    if (len == 0 || len >= sizeof(s_channel_hint.ssid)) return false;
    memset(&s_channel_hint, 0, sizeof(s_channel_hint));
    memcpy(s_channel_hint.ssid, ssid, len);
    s_channel_hint.channel = channel;
    return true;
}

bool wifi_mgr_get_connected_channel(uint8_t *channel) {
    if (!s_inited || !channel || !wifi_mgr_is_connected()) return false;
    uint8_t ch = 0;
    if (!hl_wifi_plat_get_channel(&ch) || ch == 0) return false;
    *channel = ch;
    return true;
}

void wifi_mgr_disconnect(void) {
    if (!s_inited) return;
    atomic_store(&s_keep_connected, false);    /* suppress auto-reconnect */
    xTimerStop(s_reconnect_timer, 0);
    hl_wifi_plat_disconnect();
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
}

bool wifi_mgr_joining(char *ssid, size_t cap) {
    taskENTER_CRITICAL();
    bool joining = s_join_ssid[0] != '\0';
    if (joining && ssid && cap) {
        size_t n = strnlen(s_join_ssid, sizeof(s_join_ssid));
        if (n >= cap) n = cap - 1;
        memcpy(ssid, s_join_ssid, n);
        ssid[n] = '\0';
    }
    taskEXIT_CRITICAL();
    return joining;
}

bool wifi_mgr_is_connected(void) {
    if (!s_inited) return false;
    return (xEventGroupGetBits(s_events) & BIT_GOT_IP) != 0;
}

int wifi_mgr_scan(wifi_scan_entry_t *out, int max_entries, uint8_t channel, const char *target_ssid) {
    if (!s_inited || !out || max_entries <= 0) return 0;

    for (int i = 0; i < 20 && !atomic_load(&s_sta_idle) && !wifi_mgr_is_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!atomic_load(&s_sta_idle) && !wifi_mgr_is_connected()) {
        /* Still joining (e.g. a post-association reconnect): its scan writes the same unlocked SDK list. */
        ESP_LOGI(TAG, "wifi join in progress, skipping scan");
        return -1;
    }
    if (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        ESP_LOGI(TAG, "scan already in progress, skipping");
        return -1;
    }
    if (atomic_load(&s_connect_pending)) {
        ESP_LOGI(TAG, "wifi connect pending, skipping scan");
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }

    ESP_LOGI(TAG, "starting wifi scan (ch=%u%s)...", channel, target_ssid ? ", one network" : "");
    hl_wifi_plat_scan_clear();
    xEventGroupClearBits(s_events, BIT_SCAN_DONE);
    atomic_store(&s_scanning, true);
    if (hl_wifi_plat_scan_start(channel, target_ssid) != 0) {
        atomic_store(&s_scanning, false);
        ESP_LOGW(TAG, "scan_start failed");
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_SCAN_DONE, pdTRUE, pdFALSE, pdMS_TO_TICKS(SCAN_TIMEOUT_MS));
    atomic_store(&s_scanning, false);
    if (!(bits & BIT_SCAN_DONE)) {
        ESP_LOGW(TAG, "scan timed out");
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    if (atomic_load(&s_connect_pending)) {
        ESP_LOGI(TAG, "scan cancelled for pending wifi connect");
        hl_wifi_plat_scan_clear();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }

    hl_wifi_ap_t *recs = calloc(SCAN_MAX_RECORDS, sizeof(*recs));
    if (!recs) {
        hl_wifi_plat_scan_clear();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    int want = hl_wifi_plat_scan_results(recs, SCAN_MAX_RECORDS);   /* strongest first */
    ESP_LOGI(TAG, "scan complete, %d APs found", want);

    int n = 0;
    for (int i = 0; i < want; i++) {
        const char *ssid = recs[i].ssid;
        if (ssid[0] == '\0') continue;
        int found = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(out[j].ssid, ssid) == 0) { found = j; break; }
        }
        if (found >= 0) {
            if (recs[i].rssi > out[found].rssi) out[found].rssi = recs[i].rssi;
            if (out[found].auth_mode == 0) out[found].auth_mode = recs[i].auth;
            continue;
        }
        if (n >= max_entries) continue;
        memset(&out[n], 0, sizeof(out[n]));
        memcpy(out[n].ssid, ssid, strnlen(ssid, sizeof(out[n].ssid) - 1));
        out[n].rssi = recs[i].rssi;
        out[n].auth_mode = recs[i].auth;
        int cached = -1;
        for (int j = 0; j < s_bssid_cache_count; j++) {
            if (strcmp(s_bssid_cache[j].ssid, ssid) == 0) { cached = j; break; }
        }
        if (cached < 0 && s_bssid_cache_count < MAX_CACHED_SCANS) cached = s_bssid_cache_count++;
        if (cached >= 0) {
            bssid_cache_entry_t *e = &s_bssid_cache[cached];
            memset(e->ssid, 0, sizeof(e->ssid));
            memcpy(e->ssid, ssid, strnlen(ssid, sizeof(e->ssid) - 1));
            memcpy(e->bssid, recs[i].bssid, sizeof(e->bssid));
            e->rssi = recs[i].rssi;
            e->channel = recs[i].channel;
        }
        n++;
    }
    free(recs);
    hl_wifi_plat_scan_clear();   /* results copied: release the SDK's list */
    xSemaphoreGive(s_scan_mutex);
    ESP_LOGI(TAG, "scan: %d records -> %d unique SSIDs", want, n);
    return n;
}

int wifi_mgr_scan_and_cache(void) {
    wifi_scan_entry_t *fresh = calloc(MAX_CACHED_SCANS, sizeof(*fresh));
    if (!fresh) return 0;
    int n = wifi_mgr_scan(fresh, MAX_CACHED_SCANS, 0, NULL);
    if (n > 0) {
        xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
        memcpy(s_cache, fresh, sizeof(*fresh) * n);
        s_cache_count = n;
        xSemaphoreGive(s_cache_mutex);
        ESP_LOGI(TAG, "cached %d networks", n);
    }
    free(fresh);
    return n > 0 ? n : 0;
}

bool wifi_mgr_cached_scan_has(const char *ssid) {
    if (!ssid || !ssid[0] || !s_cache_mutex) return false;
    bool found = false;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < s_cache_count && !found; i++) found = strcmp(s_cache[i].ssid, ssid) == 0;
    xSemaphoreGive(s_cache_mutex);
    return found;
}

int wifi_mgr_get_cached_scan(wifi_scan_entry_t *out, int max_entries) {
    if (!out || max_entries <= 0 || !s_cache_mutex) return 0;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    int n = s_cache_count > max_entries ? max_entries : s_cache_count;
    memcpy(out, s_cache, sizeof(*out) * n);
    xSemaphoreGive(s_cache_mutex);
    return n;
}

int wifi_mgr_scan_and_merge_cache(void) {
    wifi_scan_entry_t *fresh = calloc(MAX_CACHED_SCANS, sizeof(*fresh));
    if (!fresh) return 0;
    int n = wifi_mgr_scan(fresh, MAX_CACHED_SCANS, 0, NULL);
    if (n <= 0) {
        free(fresh);
        return 0;
    }
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < n; i++) {
        bool merged = false;
        for (int j = 0; j < s_cache_count; j++) {
            if (strcmp(fresh[i].ssid, s_cache[j].ssid) == 0) {
                if (fresh[i].rssi > s_cache[j].rssi) {
                    s_cache[j].rssi = fresh[i].rssi;
                    s_cache[j].auth_mode = fresh[i].auth_mode;
                }
                merged = true;
                break;
            }
        }
        if (!merged && s_cache_count < MAX_CACHED_SCANS) s_cache[s_cache_count++] = fresh[i];
    }
    int total = s_cache_count;
    xSemaphoreGive(s_cache_mutex);
    free(fresh);
    ESP_LOGI(TAG, "merged scan: %d fresh, %d cached total", n, total);
    return total;
}

/* Test/diagnostic hook (not in wifi_mgr.h). */
void hl_wifi_mgr_debug(int *retry, int *backoff_ms, bool *keep, bool *connecting) {
    if (retry) *retry = atomic_load(&s_retry);
    if (backoff_ms) *backoff_ms = atomic_load(&s_backoff_ms);
    if (keep) *keep = atomic_load(&s_keep_connected);
    if (connecting) *connecting = atomic_load(&s_connecting);
}

#ifdef HL_PORT_HOST
/* Host tests only: stand in for "another task is scanning" by holding the scan mutex. */
void hl_test_hold_scan_mutex(bool hold) {
    if (hold) xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    else xSemaphoreGive(s_scan_mutex);
}
#endif
