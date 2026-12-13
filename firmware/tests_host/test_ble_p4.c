/* HomeLink-616 P4.2 host test: port/hl_ble_server.c (upstream ble_server.c logic) + P4 pairing stub on a
 * scripted hl_ble_plat fake. Single-threaded; xTaskCreate runs the task body inline. Run by run_p2_host.sh. */
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "ble_server.h"
#include "cJSON.h"
#include "hl_ble_plat.h"
#include "hl_ble_server_ext.h"
#include "stack_monitor.h"

static int fails, checks;
#define T(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- FreeRTOS / misc fakes ---- */
static TickType_t now;
TickType_t xTaskGetTickCount(void) { return now; }
void vTaskDelay(TickType_t t) { now += t; }
static jmp_buf task_exit;
static int in_task;
BaseType_t xTaskCreate(TaskFunction_t fn, const char *n, uint32_t s, void *a, UBaseType_t p, void *h) {
    (void)n; (void)s; (void)p; (void)h;
    if (in_task) { fn(a); return pdPASS; }
    in_task = 1;
    if (!setjmp(task_exit)) fn(a);
    in_task = 0;
    return pdPASS;
}
void vTaskDelete(void *t) { (void)t; longjmp(task_exit, 1); }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(hl_fake_sem_t)); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)t; assert(!s->held); s->held = 1; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { assert(s->held); s->held = 0; return pdTRUE; }
void stack_monitor_record(stack_monitor_t *s) { (void)s; }
void mbedtls_platform_zeroize(void *b, size_t n) { memset(b, 0, n); }
static bool setup_complete;
bool config_setup_complete(void) { return setup_complete; }
uint32_t esp_log_timestamp(void) { return now; }
void esp_log_write(int l, const char *tag, const char *f, ...) { (void)l; (void)tag; (void)f; }

/* ---- scripted platform ---- */
static hl_ble_ev_handler_t H;
static hl_ble_tx_reader_t R;
static int starts, stops, adv_starts, adv_stops, terms;
static hl_ble_adv_t last_adv;
static char last_name[40];
static uint8_t tx[64][200];
static size_t txlen[64];
static int ntx;
int hl_ble_plat_start(const char *n, hl_ble_ev_handler_t h, hl_ble_tx_reader_t r) {
    starts++; H = h; R = r; snprintf(last_name, sizeof last_name, "%s", n); return 0;
}
int hl_ble_plat_stop(void) { stops++; return 0; }
int hl_ble_plat_adv_start(const hl_ble_adv_t *a) { adv_starts++; last_adv = *a; return 0; }
int hl_ble_plat_adv_stop(void) { adv_stops++; return 0; }
int hl_ble_plat_terminate(uint16_t c) { (void)c; terms++; return 0; }
bool hl_ble_plat_notify(uint16_t c, const uint8_t *d, size_t l) {
    (void)c; assert(ntx < 64 && l <= 200); memcpy(tx[ntx], d, l); txlen[ntx++] = l; return true;
}
int hl_ble_plat_post(void (*fn)(void *), void *a) { hl_ble_ev_t e = {.type = HL_BLE_EV_CALL, .fn = fn, .arg = a}; H(&e); return 0; }
bool hl_ble_plat_own_addr(uint8_t a[6]) { memset(a, 0xAB, 6); return true; }

static void ev(hl_ble_ev_type_t t, int st, uint16_t v) { hl_ble_ev_t e = {.type = t, .status = st, .conn = 7, .value = v}; H(&e); }
static void rx(const void *d, size_t l) { hl_ble_ev_t e = {.type = HL_BLE_EV_RX, .conn = 7, .data = d, .len = l}; H(&e); }
static void rxs(const char *s) { rx(s, strlen(s)); }
static bool last_is(const char *s) { return ntx && txlen[ntx - 1] == strlen(s) && !memcmp(tx[ntx - 1], s, txlen[ntx - 1]); }
static int clientconn, clientdisc;
static void cc(void) { clientconn++; }
static void cd(void) { clientdisc++; }

/* Linked with -Wl,--wrap=link_pairing_handle_client_hello: count calls, then use the real P4 stub. */
static int hello_calls;
const char *__real_link_pairing_handle_client_hello(cJSON *root, char **response_json);
const char *__wrap_link_pairing_handle_client_hello(cJSON *root, char **response_json);
const char *__wrap_link_pairing_handle_client_hello(cJSON *root, char **response_json) {
    hello_calls++;
    return __real_link_pairing_handle_client_hello(root, response_json);
}

int main(void) {
    ble_callbacks_t cb = {0};
    cb.on_client_connected = cc;
    cb.on_client_disconnected = cd;
    /* start + sync + advertising */
    ble_server_start("MuseGadget-3025D9", &cb);
    T(starts == 1 && !strcmp(last_name, "MuseGadget-3025D9") && ble_server_is_started() && !ble_server_is_synced());
    ev(HL_BLE_EV_SYNC, 0, 0);
    T(ble_server_is_synced() && adv_starts == 0); /* not enabled yet */
    ble_server_begin_advertising();
    T(adv_starts == 1 && ble_server_is_advertising());
    T(last_adv.mfg[0] == 0xFF && last_adv.mfg[1] == 0xFF && last_adv.mfg[2] == 0 && last_adv.itvl_min_ms == 0 &&
      !strcmp(last_adv.name, "MuseGadget-3025D9"));
    /* connect, subscribe, mtu */
    ev(HL_BLE_EV_CONNECT, 0, 0);
    T(ble_server_has_connection() && !ble_server_is_advertising());
    T(!hl_ble_server_subscribed() && hl_ble_server_mtu() == 23);
    { uint8_t p[4] = {1, 2, 3, 4}; T(!hl_ble_server_notify_raw(p, 4) && ntx == 0); } /* ext: not subscribed */
    rxs("{\"action\":\"get_version\"}");
    T(ntx == 0); /* not subscribed: nothing goes out */
    rxs("{\"action\":\"set_wifi\"}");
    T(ntx == 0); /* even an allowlisted status is not notified before the client subscribes */
    ev(HL_BLE_EV_SUBSCRIBE, 0, 1);
    T(clientconn == 1);
    ev(HL_BLE_EV_MTU, 0, 185);
    T(hl_ble_server_subscribed() && hl_ble_server_mtu() == 185);
    {
        uint8_t p[4] = {9, 8, 7, 6}; /* ext: raw notify = exactly one unframed notification */
        T(hl_ble_server_notify_raw(p, 4) && ntx == 1 && txlen[0] == 4 && !memcmp(tx[0], p, 4));
        ntx = 0;
    }
    /* plaintext gates */
    rxs("{\"action\":\"get_version\"}");
    T(ntx == 0); /* version: not allowlisted -> suppressed */
    rxs("{\"action\":\"provision_v2\",\"ssid\":\"x\"}");
    T(ntx == 1 && last_is("error_encryption_required"));
    rxs("{\"action\":\"set_wifi\"}");
    T(ntx == 2 && last_is("error_encryption_required"));
    rxs("{\"action\":\"pairing_client_hello\"}");
    T(ntx == 3 && last_is("error_pairing_unavailable"));
    rxs("{\"action\":\"pairing_encrypted\"}");
    T(ntx == 4 && last_is("error_pairing_decrypt") && terms == 1); /* + delayed disconnect */
    rxs("not json");
    T(ntx == 4); /* error_invalid_command suppressed */
    rxs("{\"action\":\"nope\"}");
    T(ntx == 4);
    {
        char deep[80];
        memset(deep, '[', 40);
        deep[40] = 0;
        rxs(deep);
        T(ntx == 4); /* depth > 32 rejected, suppressed */
    }
    {
        /* Valid JSON nested 33 deep with a sensitive action: only the depth gate stops it from being dispatched
         * (cJSON itself accepts it and would answer error_encryption_required). */
        char deep[256];
        int n = snprintf(deep, sizeof deep, "{\"action\":\"set_wifi\",\"x\":");
        for (int i = 0; i < 32; i++) deep[n++] = '[';
        for (int i = 0; i < 32; i++) deep[n++] = ']';
        deep[n++] = '}';
        deep[n] = 0;
        rxs(deep);
        T(ntx == 4);
        /* 31 deep: accepted -> dispatched */
        n = snprintf(deep, sizeof deep, "{\"action\":\"set_wifi\",\"x\":");
        for (int i = 0; i < 30; i++) deep[n++] = '[';
        for (int i = 0; i < 30; i++) deep[n++] = ']';
        deep[n++] = '}';
        deep[n] = 0;
        rxs(deep);
        T(ntx == 5 && last_is("error_encryption_required"));
    }
    /* TX read returns last plaintext status */
    {
        uint8_t b[64];
        size_t n = R(b, sizeof b);
        T(n == strlen("error_encryption_required") && !memcmp(b, "error_encryption_required", n));
    }
    /* RX reassembly: 3 chunks -> provision_v2 -> encryption_required */
    {
        const char *m = "{\"action\":\"provision_v2\",\"ssid\":\"abc\"}";
        size_t L = strlen(m), p = L / 3;
        uint8_t c[3][64];
        size_t cl[3];
        size_t off[4] = {0, p, 2 * p, L};
        for (int i = 0; i < 3; i++) {
            c[i][0] = 0xFE; c[i][1] = (uint8_t)i; c[i][2] = 3;
            memcpy(c[i] + 3, m + off[i], off[i + 1] - off[i]);
            cl[i] = 3 + off[i + 1] - off[i];
        }
        int before = ntx;
        rx(c[0], cl[0]); rx(c[1], cl[1]);
        T(ntx == before);
        rx(c[2], cl[2]);
        T(ntx == before + 1 && last_is("error_encryption_required"));
        before = ntx; /* out of order 0,2,1 -> dropped, no crash */
        rx(c[0], cl[0]); rx(c[2], cl[2]); rx(c[1], cl[1]);
        T(ntx == before);
        uint8_t z[3] = {0xFE, 0, 0}; /* total==0 resets */
        rx(z, 3);
        T(ntx == before);
        rx(c[0], cl[0]); rx(c[0], cl[0]); rx(c[1], cl[1]); rx(c[2], cl[2]); /* duplicate idx 0 restarts */
        T(ntx == before + 1 && last_is("error_encryption_required"));
    }
    /* Out-of-order must be dropped even when any order would parse: parts are JSON + two spaces, so a
     * reassembly that ignored the index (0,2,1) would still dispatch set_wifi and answer. */
    {
        const char *p0 = "{\"action\":\"set_wifi\"}";
        uint8_t c0[64], c1[4] = {0xFE, 1, 3, ' '}, c2[4] = {0xFE, 2, 3, ' '};
        c0[0] = 0xFE; c0[1] = 0; c0[2] = 3;
        memcpy(c0 + 3, p0, strlen(p0));
        int before = ntx;
        rx(c0, 3 + strlen(p0)); rx(c2, 4); rx(c1, 4);
        T(ntx == before);
        rx(c0, 3 + strlen(p0)); rx(c1, 4); rx(c2, 4); /* in order: accepted */
        T(ntx == before + 1 && last_is("error_encryption_required"));
    }
    /* oversize reassembly (> 8192) dropped */
    {
        uint8_t c[203];
        c[0] = 0xFE; c[2] = 50;
        memset(c + 3, 'a', 200);
        int before = ntx;
        for (int i = 0; i < 50; i++) { c[1] = (uint8_t)i; rx(c, sizeof c); }
        T(ntx == before);
    }
    /* chunked TX framing at mtu 185: usable = min(185-3,160)-3 = 157 */
    {
        char big[401];
        memset(big, 'Q', 400);
        big[400] = 0;
        int before = ntx;
        ble_server_send_chunked(big);
        T(ntx == before + 3);
        for (int i = 0; i < 3; i++) T(tx[before + i][0] == 0xFE && tx[before + i][1] == i && tx[before + i][2] == 3);
        T(txlen[before] == 160 && txlen[before + 1] == 160 && txlen[before + 2] == 3 + 400 - 314);
    }
    /* mtu 23: usable 17 */
    ev(HL_BLE_EV_MTU, 0, 23);
    {
        int before = ntx;
        ble_server_send_chunked("0123456789012345678");
        T(ntx == before + 2 && txlen[before] == 20 && txlen[before + 1] == 5);
    }
    /* disconnect -> state cleared, readvertise */
    int a0 = adv_starts;
    ev(HL_BLE_EV_DISCONNECT, 0x13, 0);
    T(!ble_server_has_connection() && clientdisc == 1 && adv_starts == a0 + 1 && ble_server_is_advertising());
    T(!hl_ble_server_subscribed() && hl_ble_server_mtu() == 23); /* ext: cleared on disconnect */
    {
        int before = ntx;
        ble_server_send_status("error_encryption_required");
        T(ntx == before); /* no link -> nothing */
    }
    /* connect-failed -> readvertise */
    a0 = adv_starts;
    ev(HL_BLE_EV_CONNECT, 0x3e, 0);
    T(adv_starts == a0 + 1);
    /* setup complete: no advertising after disconnect, hello refused */
    ev(HL_BLE_EV_CONNECT, 0, 0);
    ev(HL_BLE_EV_SUBSCRIBE, 0, 1);
    setup_complete = true;
    int hello0 = hello_calls;
    rxs("{\"action\":\"pairing_client_hello\"}");
    T(last_is("error_pairing_unavailable") && hello_calls == hello0); /* refused before reaching pairing */
    a0 = adv_starts;
    ev(HL_BLE_EV_DISCONNECT, 0x13, 0);
    T(adv_starts == a0);
    setup_complete = false;
    /* stop_advertising / begin again */
    ble_server_begin_advertising();
    T(ble_server_is_advertising());
    ble_server_stop_advertising(false);
    T(!ble_server_is_advertising());
    /* power_off -> plat_stop, restart works */
    T(ble_server_power_off() && stops == 1 && !ble_server_is_started());
    ble_server_start("MuseGadget-3025D9", &cb);
    T(starts == 2 && ble_server_is_started());
    ev(HL_BLE_EV_SYNC, 0, 0);
    ble_server_begin_advertising();
    T(ble_server_is_advertising());
    /* reset event clears pairing/rx state and notifies */
    int cd0 = clientdisc;
    ev(HL_BLE_EV_RESET, 5, 0);
    T(!ble_server_is_synced() && clientdisc == cd0 + 1);
    /* full shutdown blocks restart */
    ev(HL_BLE_EV_SYNC, 0, 0);
    ble_server_full_shutdown();
    T(stops == 2 && !ble_server_is_started());
    ble_server_start("x", &cb);
    T(starts == 2 && !ble_server_is_started());
    uint8_t a[6];
    T(!ble_server_own_address(a));
    printf("P4 BLE HOST TEST: %d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "ALL PASS");
    return fails ? 1 : 0;
}
