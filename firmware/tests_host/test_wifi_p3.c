/* Host test for HomeLink P3: port/hl_wifi_mgr.c (Muse wifi_mgr.h behaviour) on a scripted fake platform.
 * Single-threaded model of the firmware:
 *  - a simulated millisecond clock; vTaskDelay / waits advance it;
 *  - "radio" actions (connect, scan) complete after a scripted delay by delivering events through the same
 *    non-blocking callback the BL platform uses, from inside the clock advance (like the async_event loop);
 *  - FreeRTOS one-shot timers fire when the clock passes their deadline.
 * Scenarios mirror HOMELINK_P3_WIFI_DESIGN_20261028.md §2 / upstream test_link_wifi_scan_contract.py. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "event_groups.h"
#include "hl_wifi_plat.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"
#include "timers.h"
#include "wifi_mgr.h"

void hl_wifi_mgr_debug(int *retry, int *backoff_ms, bool *keep, bool *connecting);

/* ---------------- simulated clock + pending "radio" events ---------------- */
static TickType_t s_now;
typedef struct { TickType_t at; hl_wifi_event_t ev; uint16_t reason; bool used; } pend_t;
static pend_t s_pend[32];
static hl_wifi_event_cb_t s_cb;

struct hl_fake_tmr { TickType_t period, deadline; bool active; TimerCallbackFunction_t cb; };
static struct hl_fake_tmr s_tmrs[4];
static int s_ntmr;

static void post_at(TickType_t delay, hl_wifi_event_t ev, uint16_t reason) {
    for (int i = 0; i < 32; i++)
        if (!s_pend[i].used) { s_pend[i] = (pend_t){s_now + delay, ev, reason, true}; return; }
    abort();
}
static void cancel_pending(hl_wifi_event_t ev) {
    for (int i = 0; i < 32; i++) if (s_pend[i].used && s_pend[i].ev == ev) s_pend[i].used = false;
}

/* advance clock 1 ms at a time, delivering due events, timers and queued worker items */
static void run_worker_items(void);
static int s_worker_lag;           /* ticks a queued item waits before the worker runs (task latency) */
static int s_worker_wait;
static bool s_in_event_ctx;        /* true while delivering a radio event or a timer callback */
static int s_connect_in_event_ctx; /* platform connect called from event/timer context: must stay 0 */
static void advance(TickType_t ms) {
    for (TickType_t k = 0; k < ms; k++) {
        s_now++;
        s_in_event_ctx = true;
        for (int i = 0; i < 32; i++)
            if (s_pend[i].used && s_pend[i].at <= s_now) { s_pend[i].used = false; s_cb(s_pend[i].ev, s_pend[i].reason); }
        for (int i = 0; i < s_ntmr; i++)
            if (s_tmrs[i].active && s_tmrs[i].deadline <= s_now) { s_tmrs[i].active = false; s_tmrs[i].cb(&s_tmrs[i]); }
        s_in_event_ctx = false;
        run_worker_items();
    }
}

/* The connect worker is a blocking receive loop. Single-threaded model: each clock tick with queued items
 * enters the real worker function; when the queue is empty its xQueueReceive "blocks" by longjmp-ing back here.
 * The worker keeps no locals across items, so re-entering it per batch is equivalent. */
#include <setjmp.h>
struct hl_fake_q { uint8_t items[8]; int head, count; };
static QueueHandle_t s_q;
static TaskFunction_t s_worker;
static void *s_worker_arg;
static jmp_buf s_worker_exit;
static bool s_in_worker;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item) {
    (void)len; if (item != 1) abort();
    s_q = calloc(1, sizeof(struct hl_fake_q));
    return s_q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    (void)wait;
    if (q->count >= 8) return pdFALSE;
    q->items[(q->head + q->count) % 8] = *(const uint8_t *)item;
    q->count++;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) {
    (void)wait;
    if (!s_in_worker) abort();
    if (q->count == 0) longjmp(s_worker_exit, 1);   /* "block": leave the worker until more items arrive */
    *(uint8_t *)item = q->items[q->head];
    q->head = (q->head + 1) % 8;
    q->count--;
    return pdTRUE;
}
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, void *h) {
    (void)name; (void)stack; (void)prio; (void)h;
    s_worker = fn; s_worker_arg = arg;
    return pdPASS;
}
static void run_worker_items(void) {
    if (!s_worker || !s_q || s_q->count == 0 || s_in_worker) { s_worker_wait = 0; return; }
    if (s_worker_wait++ < s_worker_lag) return;
    s_worker_wait = 0;
    s_in_worker = true;
    if (setjmp(s_worker_exit) == 0) s_worker(s_worker_arg);
    s_in_worker = false;
}

/* ---------------- FreeRTOS fakes ---------------- */
TickType_t xTaskGetTickCount(void) { return s_now; }
void vTaskDelay(TickType_t t) { advance(t ? t : 1); }
static int s_crit;
void taskENTER_CRITICAL(void) { s_crit++; }
void taskEXIT_CRITICAL(void) { s_crit--; }

struct hl_fake_eg { EventBits_t bits; };
EventGroupHandle_t xEventGroupCreate(void) { return calloc(1, sizeof(struct hl_fake_eg)); }
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t b) { return g->bits |= b; }
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t b) { EventBits_t o = g->bits; g->bits &= ~b; return o; }
EventBits_t xEventGroupGetBits(EventGroupHandle_t g) { return g->bits; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t b, BaseType_t clear, BaseType_t all, TickType_t t) {
    TickType_t end = (t == portMAX_DELAY) ? (TickType_t)-1 : s_now + t;
    for (;;) {
        EventBits_t hit = g->bits & b;
        if (all ? hit == b : hit != 0) { EventBits_t r = g->bits; if (clear) g->bits &= ~b; return r; }
        if (s_now >= end) return g->bits;
        advance(1);
    }
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(hl_fake_sem_t)); }
static SemaphoreHandle_t s_steal_mutex_hook;  /* simulate another task holding the scan mutex */
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) {
    TickType_t end = (t == portMAX_DELAY) ? (TickType_t)-1 : s_now + t;
    for (;;) {
        if (!s->held) { s->held = 1; return pdTRUE; }
        if (s_now >= end) return pdFALSE;
        advance(1);
    }
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { if (!s->held) abort(); s->held = 0; return pdTRUE; }

TimerHandle_t xTimerCreate(const char *n, TickType_t p, UBaseType_t r, void *id, TimerCallbackFunction_t cb) {
    (void)n; (void)r; (void)id;
    struct hl_fake_tmr *t = &s_tmrs[s_ntmr++];
    *t = (struct hl_fake_tmr){p, 0, false, cb};
    return t;
}
BaseType_t xTimerChangePeriod(TimerHandle_t t, TickType_t p, TickType_t w) { (void)w; t->period = p; t->deadline = s_now + p; t->active = true; return pdPASS; }
BaseType_t xTimerStop(TimerHandle_t t, TickType_t w) { (void)w; t->active = false; return pdPASS; }

/* ESP_LOG sink (port/include/esp_log.h) */
uint32_t esp_log_timestamp(void) { return s_now; }
static bool s_verbose;
void esp_log_write(int level, const char *tag, const char *fmt, ...) {
    (void)level; (void)tag;
    if (!s_verbose) return;
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
}

/* ---------------- scripted platform ---------------- */
static hl_wifi_ap_t s_air[40];   /* what a scan "sees", strongest first */
static int s_nair;
static int s_connect_calls, s_scan_calls, s_disconnect_calls, s_scan_clears;
static hl_wifi_connect_req_t s_last_req;
static char s_last_ssid[33], s_last_pw[65];
static uint8_t s_last_bssid[6];
static bool s_last_bssid_set;
static int s_connect_outcomes[16];  /* per connect call: 1 = success, 0 = fail */
static int s_n_outcomes;
static TickType_t s_scan_ms = 2000;
static bool s_associated;

int hl_wifi_plat_init(hl_wifi_event_cb_t cb) { s_cb = cb; return 0; }
int hl_wifi_plat_scan_start(uint8_t channel, const char *ssid) {
    (void)channel; (void)ssid;
    s_scan_calls++;
    post_at(s_scan_ms, HL_WIFI_EV_SCAN_DONE, 0);
    return 0;
}
int hl_wifi_plat_scan_results(hl_wifi_ap_t *out, int max) {
    int n = s_nair < max ? s_nair : max;
    memcpy(out, s_air, sizeof(*out) * (size_t)n);
    return n;
}
void hl_wifi_plat_scan_clear(void) { s_scan_clears++; }
int hl_wifi_plat_connect(const hl_wifi_connect_req_t *req) {
    if (s_in_event_ctx) s_connect_in_event_ctx++;
    int idx = s_connect_calls++;
    s_last_req = *req;
    snprintf(s_last_ssid, sizeof s_last_ssid, "%s", req->ssid);
    snprintf(s_last_pw, sizeof s_last_pw, "%s", req->password);
    s_last_bssid_set = req->bssid != NULL;
    if (req->bssid) memcpy(s_last_bssid, req->bssid, 6);
    int ok = idx < s_n_outcomes ? s_connect_outcomes[idx] : 0;
    if (ok == 1) {
        post_at(300, HL_WIFI_EV_CONNECTED, 0);
        post_at(800, HL_WIFI_EV_GOT_IP, 0);
    } else if (ok == 2) {
        post_at(3000, HL_WIFI_EV_DISCONNECTED, 15);   /* slow failing join (long join scan) */
    } else {
        post_at(500, HL_WIFI_EV_DISCONNECTED, 15);
    }
    return 0;
}
int hl_wifi_plat_disconnect(void) {
    s_disconnect_calls++;
    cancel_pending(HL_WIFI_EV_CONNECTED);
    cancel_pending(HL_WIFI_EV_GOT_IP);
    if (s_associated) post_at(10, HL_WIFI_EV_DISCONNECTED, 8);
    s_associated = false;
    return 0;
}
bool hl_wifi_plat_get_channel(uint8_t *ch) { *ch = 6; return true; }
/* SYNC 14aa2e13 (#469): the associated AP. Off by default so the older tests keep the cache they scripted. */
static bool s_ap_info;
static hl_wifi_ap_t s_ap_now;
static int s_get_ap_in_event_ctx;
bool hl_wifi_plat_get_ap(uint8_t bssid[6], int8_t *rssi, uint8_t *channel) {
    if (s_in_event_ctx) s_get_ap_in_event_ctx++;
    if (!s_ap_info) return false;
    memcpy(bssid, s_ap_now.bssid, 6);
    *rssi = s_ap_now.rssi;
    *channel = s_ap_now.channel;
    return true;
}
bool hl_wifi_plat_get_mac(uint8_t mac[6]) { memset(mac, 0x11, 6); return true; }
void *hl_wifi_plat_netif(void) { return NULL; }

static void outcomes(int n, ...) {
    va_list ap; va_start(ap, n);
    for (int i = 0; i < n; i++) s_connect_outcomes[s_n_outcomes + i] = va_arg(ap, int);
    s_n_outcomes += n;
    va_end(ap);
}
static hl_wifi_ap_t ap(const char *ssid, int rssi, int ch, int auth, uint8_t b5) {
    hl_wifi_ap_t a; memset(&a, 0, sizeof a);
    snprintf(a.ssid, sizeof a.ssid, "%s", ssid);
    a.rssi = (int8_t)rssi; a.channel = (uint8_t)ch; a.auth = (uint8_t)auth;
    uint8_t b[6] = {0x02, 0, 0, 0, 0, b5}; memcpy(a.bssid, b, 6);
    return a;
}

/* ---------------- checks ---------------- */
static int g_n, g_fail;
#define CHECK(c) do { g_n++; if (!(c)) { g_fail++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void t_scan_collapse(void) {
    s_nair = 0;
    s_air[s_nair++] = ap("Home", -30, 1, 3, 1);
    s_air[s_nair++] = ap("Office", -40, 6, 3, 2);
    s_air[s_nair++] = ap("Home", -45, 36, 0, 3);     /* 2nd BSSID of Home, weaker */
    s_air[s_nair++] = ap("", -50, 11, 3, 4);          /* hidden: dropped */
    s_air[s_nair++] = ap("Cafe", -60, 11, 0, 5);      /* open */
    s_air[s_nair++] = ap("Mesh", -65, 1, 0, 6);       /* first BSSID open ... */
    s_air[s_nair++] = ap("Mesh", -70, 6, 3, 7);       /* ... second secured -> secure */
    wifi_scan_entry_t out[8];
    TickType_t t0 = s_now;
    int n = wifi_mgr_scan(out, 8, 0, NULL);
    CHECK(n == 4);
    CHECK(s_now - t0 >= s_scan_ms);                    /* waited for SCAN_DONE */
    CHECK(!strcmp(out[0].ssid, "Home") && out[0].rssi == -30 && out[0].auth_mode == 3);
    CHECK(!strcmp(out[1].ssid, "Office") && !strcmp(out[2].ssid, "Cafe") && !strcmp(out[3].ssid, "Mesh"));
    CHECK(out[2].auth_mode == 0);                      /* open stays open */
    CHECK(out[3].auth_mode == 3);                      /* any BSSID secured -> secured */
    for (int i = 1; i < n; i++) CHECK(out[i - 1].rssi >= out[i].rssi);
    wifi_scan_entry_t two[2];
    CHECK(wifi_mgr_scan(two, 2, 0, NULL) == 2);       /* capped at caller buffer */
    CHECK(s_scan_clears >= 4);                         /* SDK list cleared before and after each scan */

    /* Defensive: if the platform ever returns a weaker BSSID before a stronger one of the same SSID,
       the entry still reports the best RSSI (BL scanlist_dump sorts, but don't depend on it here). */
    s_nair = 0;
    s_air[s_nair++] = ap("Dual", -70, 1, 3, 8);
    s_air[s_nair++] = ap("Dual", -35, 36, 3, 9);
    CHECK(wifi_mgr_scan(out, 8, 0, NULL) == 1 && out[0].rssi == -35);
}

static void t_cache_merge(void) {
    s_nair = 0;
    s_air[s_nair++] = ap("Home", -30, 1, 3, 1);
    s_air[s_nair++] = ap("Office", -40, 6, 3, 2);
    CHECK(wifi_mgr_scan_and_cache() == 2);
    CHECK(wifi_mgr_cached_scan_has("Office") && !wifi_mgr_cached_scan_has("Cafe") && !wifi_mgr_cached_scan_has(""));
    s_nair = 0;
    s_air[s_nair++] = ap("Cafe", -55, 11, 0, 5);      /* refresh misses Home/Office (BLE coex) */
    s_air[s_nair++] = ap("Home", -20, 1, 3, 1);       /* Home seen stronger */
    CHECK(wifi_mgr_scan_and_merge_cache() == 3);       /* kept + appended */
    wifi_scan_entry_t c[8];
    int n = wifi_mgr_get_cached_scan(c, 8);
    CHECK(n == 3);
    bool home_updated = false;
    for (int i = 0; i < n; i++) if (!strcmp(c[i].ssid, "Home")) home_updated = c[i].rssi == -20;
    CHECK(home_updated);
}

static void t_connect_cached_bssid_and_hint(void) {
    /* Home was scanned with bssid ...:01 on ch1 -> connect pins that BSSID + channel */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    CHECK(wifi_mgr_connect("Home", "pw-home", WIFI_KNOWN_AUTH_PSK, 10000));
    CHECK(s_last_bssid_set && s_last_bssid[5] == 1 && s_last_req.channel == 1);
    CHECK(!strcmp(s_last_pw, "pw-home"));
    CHECK(wifi_mgr_is_connected());
    uint8_t ch = 0;
    CHECK(wifi_mgr_get_connected_channel(&ch) && ch == 6);
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);
    CHECK(!wifi_mgr_is_connected());

    /* channel hint: invalid ones rejected; valid one -> fast scan on channel, BSSID NOT pinned */
    CHECK(!wifi_mgr_seed_channel_hint("Hidden", 0) && !wifi_mgr_seed_channel_hint("Hidden", 14));
    CHECK(!wifi_mgr_seed_channel_hint("Hidden", 38) && !wifi_mgr_seed_channel_hint("Hidden", 150));
    CHECK(!wifi_mgr_seed_channel_hint("", 6) && !wifi_mgr_seed_channel_hint(NULL, 6));
    CHECK(wifi_mgr_seed_channel_hint("Hidden", 149) && wifi_mgr_seed_channel_hint("Hidden", 36));
    CHECK(wifi_mgr_seed_channel_hint("Hidden", 6));
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    CHECK(wifi_mgr_connect("Hidden", "pw2", WIFI_KNOWN_AUTH_PSK, 10000));
    CHECK(!s_last_bssid_set && s_last_req.channel == 6);
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);
}

static void t_initial_retry_then_fail(void) {
    s_n_outcomes = s_connect_calls = 0; outcomes(4, 0, 0, 0, 0);
    char j[33] = {0};
    CHECK(!wifi_mgr_joining(j, sizeof j));
    CHECK(!wifi_mgr_connect("Nope", "x", WIFI_KNOWN_AUTH_PSK, 20000));
    CHECK(s_connect_calls == 4);                       /* 1 + MAX_INITIAL_RETRY(3) */
    int retry, backoff; bool keep, connecting;
    hl_wifi_mgr_debug(&retry, &backoff, &keep, &connecting);
    CHECK(!keep && !connecting);
    CHECK(!wifi_mgr_joining(j, sizeof j));
    advance(120000);                                   /* nothing reconnects after a reported failure */
    CHECK(s_connect_calls == 4);

    /* succeeds on the 3rd attempt */
    s_n_outcomes = s_connect_calls = 0; outcomes(3, 0, 0, 1);
    CHECK(wifi_mgr_connect("Flaky", "x", WIFI_KNOWN_AUTH_PSK, 20000) && s_connect_calls == 3);
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);

    /* timeout shorter than the join -> false, and join is torn down */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    int d0 = s_disconnect_calls;
    CHECK(!wifi_mgr_connect("Slow", "x", WIFI_KNOWN_AUTH_PSK, 400));       /* GOT_IP would arrive at 800 ms */
    CHECK(s_disconnect_calls > d0);
    advance(2000);
    CHECK(!wifi_mgr_is_connected());                   /* the late GOT_IP was cancelled */
}

static void t_post_association_backoff(void) {
    s_n_outcomes = s_connect_calls = 0;
    outcomes(1, 1);                                    /* connect OK */
    outcomes(6, 0, 0, 0, 0, 0, 0);                     /* 6 failed reconnects */
    outcomes(1, 1);                                    /* then recovers */
    CHECK(wifi_mgr_connect("Home", "pw-home", WIFI_KNOWN_AUTH_PSK, 10000));
    s_associated = true;
    /* AP goes away */
    TickType_t t_drop = s_now;
    s_cb(HL_WIFI_EV_DISCONNECTED, 4);
    s_associated = false;
    CHECK(!wifi_mgr_is_connected());
    /* expected reconnect attempts at +1s, then (1s + 0.5s fail) + 2s, +4s, +8s, +16s, +32s; next wait 60s */
    TickType_t attempts[8]; int na = 0, last = s_connect_calls;
    while (s_now - t_drop < 200000 && na < 8) {
        advance(1);
        if (s_connect_calls != last) { attempts[na++] = s_now - t_drop; last = s_connect_calls; }
    }
    CHECK(na == 7);
    int expect_gap[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000};  /* gap from previous failure event */
    TickType_t prev_fail = 0;
    for (int i = 0; i < na && i < 7; i++) {
        TickType_t gap = attempts[i] - prev_fail;
        CHECK(gap == (TickType_t)expect_gap[i]);
        if (gap != (TickType_t)expect_gap[i]) printf("    attempt %d gap %u expected %d\n", i, (unsigned)gap, expect_gap[i]);
        prev_fail = attempts[i] + 500;                 /* fake fails 500 ms after connect */
    }
    CHECK(!s_last_bssid_set && s_last_req.channel == 0);  /* reconnect by SSID on all channels */
    advance(1000);
    CHECK(wifi_mgr_is_connected());                    /* 8th attempt succeeded */
    int retry, backoff; bool keep, connecting;
    hl_wifi_mgr_debug(&retry, &backoff, &keep, &connecting);
    CHECK(backoff == 1000 && keep);                    /* reset on GOT_IP */

    /* explicit disconnect suppresses reconnect */
    s_associated = true;
    int c0 = s_connect_calls;
    wifi_mgr_disconnect();
    advance(130000);
    CHECK(s_connect_calls == c0);
    CHECK(!wifi_mgr_is_connected());
}

static void t_scan_connect_arbitration(void) {
    /* connect pending -> scan yields */
    s_steal_mutex_hook = NULL;
    s_scan_ms = 3000;
    s_nair = 1; s_air[0] = ap("Home", -30, 1, 3, 1);
    /* simulate: a connect is in its join window when another task asks for a scan */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    /* drive scan from inside the connect wait: post a SCAN request via an event isn't possible in
       single-threaded model, so check the two arbitration rules directly: */
    /* rule 1: scan while scan mutex held -> -1 without touching the radio */
    int sc0 = s_scan_calls;
    extern void hl_test_hold_scan_mutex(bool hold);
    hl_test_hold_scan_mutex(true);
    wifi_scan_entry_t out[4];
    CHECK(wifi_mgr_scan(out, 4, 0, NULL) == -1 && s_scan_calls == sc0);
    /* rule 2: connect waits for the scan mutex up to its timeout, then fails without touching the radio */
    int cc0 = s_connect_calls;
    TickType_t t0 = s_now;
    CHECK(!wifi_mgr_connect("Home", "pw", WIFI_KNOWN_AUTH_PSK, 1000));
    CHECK(s_connect_calls == cc0 && s_now - t0 >= 1000);
    hl_test_hold_scan_mutex(false);
    /* rule 3: once the scan finishes, the connect proceeds */
    CHECK(wifi_mgr_connect("Home", "pw", WIFI_KNOWN_AUTH_PSK, 10000) && s_connect_calls == cc0 + 1);
    s_associated = true;

    /* rule 4: scan refused while a reconnect join is in flight (BL scan list is unlocked) */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 2); outcomes(1, 0); outcomes(1, 1);
    s_cb(HL_WIFI_EV_DISCONNECTED, 4);                  /* drop -> reconnect in 1 s */
    s_associated = false;
    advance(1000);                                     /* slow reconnect join issued (fails at +3 s) */
    CHECK(s_connect_calls == 1);
    sc0 = s_scan_calls;
    TickType_t t1 = s_now;
    CHECK(wifi_mgr_scan(out, 4, 0, NULL) == -1);       /* waited ~1 s for idle, still joining -> refused */
    CHECK(s_scan_calls == sc0 && s_now - t1 >= 1000 && s_now - t1 < 1100);
    advance(2100);                                     /* slow join fails; next reconnect in 2 s */
    CHECK(s_connect_calls == 1);
    advance(2000);                                     /* 2nd reconnect (fast fail at +500 ms) */
    CHECK(s_connect_calls == 2);
    advance(600);
    sc0 = s_scan_calls;
    t1 = s_now;
    CHECK(wifi_mgr_scan(out, 4, 0, NULL) >= 0 && s_scan_calls == sc0 + 1);   /* idle again -> scans */
    /* rule 5: reconnect timer firing during our scan is deferred until the scan ends */
    s_scan_ms = 5000;
    int cc1 = s_connect_calls;                         /* next reconnect due 4 s after the failure */
    t1 = s_now;
    CHECK(wifi_mgr_scan(out, 4, 0, NULL) >= 0);
    CHECK(s_connect_calls == cc1);                     /* nothing joined during the 5 s scan */
    advance(1000);
    CHECK(s_connect_calls == cc1 + 1);                 /* deferred reconnect ran right after */
    advance(1000);
    CHECK(wifi_mgr_is_connected());
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);
    s_scan_ms = 2000;
}

static void t_worker_races(void) {
    /* Worker latency 20 ms: a request queued by the event handler can go stale before it runs. */
    s_worker_lag = 20;

    /* A: connect() times out while a retry is queued -> the worker must drop it (no join after failure) */
    s_n_outcomes = s_connect_calls = 0; outcomes(2, 0, 1);
    int d0 = s_disconnect_calls;
    CHECK(!wifi_mgr_connect("Race", "x", WIFI_KNOWN_AUTH_PSK, 505));        /* 1st join fails at +500; retry queued; give up at 505 */
    CHECK(s_disconnect_calls > d0);
    advance(3000);
    CHECK(s_connect_calls == 1);                        /* queued retry was dropped */
    CHECK(!wifi_mgr_is_connected());

    /* B: wifi_mgr_disconnect() while a reconnect is queued -> worker must drop it */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1); outcomes(1, 1);
    CHECK(wifi_mgr_connect("Home", "pw-home", WIFI_KNOWN_AUTH_PSK, 10000));
    s_associated = true;
    s_cb(HL_WIFI_EV_DISCONNECTED, 4);                  /* drop -> reconnect timer 1 s */
    s_associated = false;
    advance(1000);                                      /* timer fired, reconnect queued, worker 20 ms away */
    CHECK(s_connect_calls == 1);
    wifi_mgr_disconnect();
    advance(3000);
    CHECK(s_connect_calls == 1);                        /* queued reconnect dropped */

    CHECK(s_connect_in_event_ctx == 0);                 /* no join was ever started from event/timer context */
    s_worker_lag = 0;
}

/* SYNC 14aa2e13 (#469): the AP joined is cached (upstream cache_connected_ap), wifi_mgr_has_cached_ap() applies
 * the RSSI floor, the next connect pins that AP, and a miss drops the cache. */
/* SYNC 093f5309 (#657): + the kind of network; declared in the verbatim wifi_mgr.h now */
void hl_wifi_mgr_note_ip_up(void);
static void t_cached_ap(void) {
    /* forget what the earlier tests cached: a failed pinned join drops the cache */
    s_nair = 0;
    s_air[s_nair++] = ap("Tmp", -30, 1, 3, 1);
    CHECK(wifi_mgr_scan_and_cache() == 1);
    s_n_outcomes = s_connect_calls = 0; outcomes(4, 0, 0, 0, 0);
    CHECK(!wifi_mgr_connect("Tmp", "x", WIFI_KNOWN_AUTH_PSK, 20000));
    CHECK(!wifi_mgr_has_cached_ap("Tmp", WIFI_KNOWN_AUTH_PSK, -100));
    CHECK(!wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -100) && !wifi_mgr_has_cached_ap("", WIFI_KNOWN_AUTH_PSK, -100) && !wifi_mgr_has_cached_ap(NULL, WIFI_KNOWN_AUTH_PSK, -100));

    /* join with no scan: nothing pinned; the AP associated with is cached at GOT_IP */
    s_ap_info = true;
    s_ap_now = ap("Den", -60, 11, 3, 0x21);
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    CHECK(wifi_mgr_connect("Den", "pw-den", WIFI_KNOWN_AUTH_PSK, 10000));
    CHECK(!s_last_bssid_set);
    CHECK(wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -75));         /* -60 >= -75 */
    CHECK(wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -60));
    CHECK(!wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -59));        /* below the caller's floor */
    CHECK(!wifi_mgr_has_cached_ap("Other", WIFI_KNOWN_AUTH_PSK, -100));
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);
    CHECK(wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -75));         /* a disconnect keeps the cache */

    /* the rejoin goes straight to that AP */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    CHECK(wifi_mgr_connect("Den", "pw-den", WIFI_KNOWN_AUTH_PSK, 10000));
    CHECK(s_last_bssid_set && s_last_bssid[5] == 0x21 && s_last_req.channel == 11);

    /* roamed while connected (post-association reconnect): the app's IP-up poll re-caches the new AP */
    s_ap_now = ap("Den", -80, 1, 3, 0x22);
    hl_wifi_mgr_note_ip_up();
    CHECK(wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -80) && !wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -75));
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);
    hl_wifi_mgr_note_ip_up();                           /* not connected: no-op */
    CHECK(wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -80));

    /* a pinned join that fails drops the cache (the caller then scans) */
    s_n_outcomes = s_connect_calls = 0; outcomes(4, 0, 0, 0, 0);
    CHECK(!wifi_mgr_connect("Den", "pw-den", WIFI_KNOWN_AUTH_PSK, 20000));
    CHECK(s_last_bssid_set && s_last_bssid[5] == 0x22);
    CHECK(!wifi_mgr_has_cached_ap("Den", WIFI_KNOWN_AUTH_PSK, -100));
    CHECK(s_get_ap_in_event_ctx == 0);                  /* the driver is never queried from event context */
    s_ap_info = false;
}

/* SYNC 093f5309 (#657 kinds, #601 failure reasons): port/hl_wifi_mgr.c against the contract in the verbatim
 * wifi_mgr.h. What this port does NOT tell apart ("not_found" / "wrong_password") is checked as "" here. */
static void t_sync3_kinds_and_reasons(void) {
    CHECK(wifi_mgr_joins(WIFI_KNOWN_AUTH_OPEN) && wifi_mgr_joins(WIFI_KNOWN_AUTH_PSK) && wifi_mgr_joins(WIFI_KNOWN_AUTH_SAE));
    CHECK(!wifi_mgr_joins(WIFI_KNOWN_AUTH_OWE) && !wifi_mgr_joins(WIFI_KNOWN_AUTH_UNKNOWN)
          && !wifi_mgr_joins(WIFI_KNOWN_AUTH_UNSUPPORTED));
    CHECK(!wifi_mgr_authmode_asks_password(0) && wifi_mgr_authmode_asks_password(3));
    /* refused at once, the radio never asked: unknown kind, a kind this build can't join, password not fitting */
    s_n_outcomes = s_connect_calls = 0;
    CHECK(!wifi_mgr_connect("Home", "pw-home", WIFI_KNOWN_AUTH_UNKNOWN, 10000) && s_connect_calls == 0);
    CHECK(!strcmp(wifi_mgr_last_join_failure(), "unsupported_security"));
    CHECK(!wifi_mgr_connect("Home", "", WIFI_KNOWN_AUTH_OWE, 10000) && s_connect_calls == 0);
    CHECK(!strcmp(wifi_mgr_last_join_failure(), "unsupported_security"));
    CHECK(!wifi_mgr_connect("Home", "", WIFI_KNOWN_AUTH_PSK, 10000) && s_connect_calls == 0);   /* secured, no password */
    CHECK(!strcmp(wifi_mgr_last_join_failure(), "unsupported_security"));
    CHECK(!wifi_mgr_connect("Home", "pw", WIFI_KNOWN_AUTH_OPEN, 10000) && s_connect_calls == 0); /* open, with one */
    CHECK(!strcmp(wifi_mgr_last_join_failure(), "unsupported_security"));
    CHECK(!wifi_mgr_has_cached_ap("Home", WIFI_KNOWN_AUTH_OWE, -100));
    /* a join the driver refuses every time: no reason this port can name */
    s_n_outcomes = s_connect_calls = 0; outcomes(4, 0, 0, 0, 0);
    CHECK(!wifi_mgr_connect("Nope", "x", WIFI_KNOWN_AUTH_PSK, 20000) && !strcmp(wifi_mgr_last_join_failure(), ""));
    /* a join that works clears it; an open network joins with no password */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    CHECK(wifi_mgr_connect("Cafe", "", WIFI_KNOWN_AUTH_OPEN, 10000) && !strcmp(wifi_mgr_last_join_failure(), ""));
    s_associated = true;
    wifi_mgr_disconnect();
    advance(50);
    /* nothing back in time */
    s_n_outcomes = s_connect_calls = 0; outcomes(1, 1);
    CHECK(!wifi_mgr_connect("Slow", "x", WIFI_KNOWN_AUTH_PSK, 400));
    CHECK(!strcmp(wifi_mgr_last_join_failure(), "no_ip"));   /* associated; GOT_IP would arrive at 800 ms */
    advance(2000);
}

int main(int argc, char **argv) {
    s_verbose = argc > 1 && !strcmp(argv[1], "-v");
    CHECK(!wifi_mgr_is_connected());
    wifi_scan_entry_t tmp[2];
    CHECK(wifi_mgr_scan(tmp, 2, 0, NULL) == 0);       /* before init */
    wifi_mgr_init();
    t_scan_collapse();
    t_cache_merge();
    t_connect_cached_bssid_and_hint();
    t_initial_retry_then_fail();
    t_post_association_backoff();
    t_scan_connect_arbitration();
    t_worker_races();
    t_cached_ap();
    t_sync3_kinds_and_reasons();
    CHECK(s_connect_in_event_ctx == 0);
    CHECK(s_crit == 0);
    printf("P3 HOST TEST: %d checks, %d failed -> %s\n", g_n, g_fail, g_fail ? "FAIL" : "ALL PASS");
    return g_fail ? 1 : 0;
}
