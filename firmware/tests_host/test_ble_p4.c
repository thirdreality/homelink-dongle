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
#include "config_store.h" /* SYNC 093f5309: config_setup_t */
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
/* SYNC 093f5309: the setup marker is read as one of three (config_store.h config_setup_t). */
static bool setup_unknown;
config_setup_t config_setup_state(void) {
    return setup_unknown ? CONFIG_SETUP_UNKNOWN : setup_complete ? CONFIG_SETUP_DONE : CONFIG_SETUP_UNSET;
}
bool config_setup_unset(void) { return config_setup_state() == CONFIG_SETUP_UNSET; }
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

/* SYNC 14aa2e13: a scripted CONFIRMED pairing session, so the decrypted provision_v2 checks of hl_ble_server.c
 * (token pair, host allowlist #505, proxy #437) can be driven on the host. The P4 pairing stub never has a session;
 * with fake_session set these wraps stand in for it (linked with --wrap, as the hello counter above):
 *   pairing_encrypted -> decrypt returns g_plain; session is confirmed; provisioning generation = 77;
 *   every status the server tries to send under the session is captured in g_enc_status (nothing is encrypted). */
static int fake_session;
static const char *g_plain;
static char g_enc_status[64];
const char *__real_link_pairing_decrypt_command(cJSON *root, char **plaintext_json);
const char *__wrap_link_pairing_decrypt_command(cJSON *root, char **plaintext_json);
const char *__wrap_link_pairing_decrypt_command(cJSON *root, char **plaintext_json) {
    if (!fake_session) return __real_link_pairing_decrypt_command(root, plaintext_json);
    *plaintext_json = strdup(g_plain);
    return NULL;
}
bool __real_link_pairing_session_confirmed(void);
bool __wrap_link_pairing_session_confirmed(void);
bool __wrap_link_pairing_session_confirmed(void) { return fake_session ? true : __real_link_pairing_session_confirmed(); }
uint32_t __real_link_pairing_mark_provisioning_active(void);
uint32_t __wrap_link_pairing_mark_provisioning_active(void);
uint32_t __wrap_link_pairing_mark_provisioning_active(void) {
    return fake_session ? 77 : __real_link_pairing_mark_provisioning_active();
}
bool __real_link_pairing_provisioning_session_valid(uint32_t generation);
bool __wrap_link_pairing_provisioning_session_valid(uint32_t generation);
bool __wrap_link_pairing_provisioning_session_valid(uint32_t generation) {
    return fake_session ? generation == 77 : __real_link_pairing_provisioning_session_valid(generation);
}
static char g_enc_reason[40];
char *__real_link_pairing_encrypt_status(const char *status, const char *reason, uint32_t generation,
                                         uint32_t *record_generation);
char *__wrap_link_pairing_encrypt_status(const char *status, const char *reason, uint32_t generation,
                                         uint32_t *record_generation);
char *__wrap_link_pairing_encrypt_status(const char *status, const char *reason, uint32_t generation,
                                         uint32_t *record_generation) {
    if (fake_session) {
        snprintf(g_enc_status, sizeof g_enc_status, "%s", status);
        snprintf(g_enc_reason, sizeof g_enc_reason, "%s", reason ? reason : "(null)");
    }
    return __real_link_pairing_encrypt_status(status, reason, generation, record_generation);
}
static int prov_calls;
static struct {
    char ssid[40], password[40], access[40], refresh[40], api[64], api2[64], noise[64];
    bool proxy_null, key_null;
    uint32_t gen;
    wifi_known_auth_t auth;
    char vm[80];
} prov;
/* SYNC 093f5309: ble_provision_cb gained auth (#657), device_key (#588) and preferred_vm_id (#644). */
static void on_prov(const char *ssid, const char *password, wifi_known_auth_t auth, const char *access_token,
                    const char *refresh_token, const char *username, const char *ota_url, bool ota_force,
                    const char *api_url, const char *api_url_v2, const char *noise_host,
                    const network_proxy_config_t *proxy, const device_key_binding_t *device_key,
                    const char *preferred_vm_id, uint32_t session_generation) {
    (void)username; (void)ota_url; (void)ota_force;
    prov_calls++;
    prov.auth = auth;
    prov.key_null = device_key == NULL;
    snprintf(prov.vm, sizeof prov.vm, "%s", preferred_vm_id);
    snprintf(prov.ssid, sizeof prov.ssid, "%s", ssid);
    snprintf(prov.password, sizeof prov.password, "%s", password);
    snprintf(prov.access, sizeof prov.access, "%s", access_token);
    snprintf(prov.refresh, sizeof prov.refresh, "%s", refresh_token);
    snprintf(prov.api, sizeof prov.api, "%s", api_url);
    snprintf(prov.api2, sizeof prov.api2, "%s", api_url_v2);
    snprintf(prov.noise, sizeof prov.noise, "%s", noise_host);
    prov.proxy_null = proxy == NULL;
    prov.gen = session_generation;
}
/* One decrypted command: returns the status the server answered with ("" = none). */
static const char *dec(const char *plain) {
    g_plain = plain;
    g_enc_status[0] = 0;
    rxs("{\"action\":\"pairing_encrypted\"}");
    return g_enc_status;
}

int main(void) {
    ble_callbacks_t cb = {0};
    cb.on_client_connected = cc;
    cb.on_client_disconnected = cd;
    cb.on_provision = on_prov;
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
    /* SYNC 093f5309: a setup marker that can't be read - no hello is taken and nothing advertises for setup */
    ev(HL_BLE_EV_CONNECT, 0, 0);
    ev(HL_BLE_EV_SUBSCRIBE, 0, 1);
    setup_unknown = true;
    hello0 = hello_calls;
    rxs("{\"action\":\"pairing_client_hello\"}");
    T(last_is("error_pairing_unavailable") && hello_calls == hello0);
    a0 = adv_starts;
    ev(HL_BLE_EV_DISCONNECT, 0x13, 0);
    T(adv_starts == a0);
    setup_unknown = false;
    /* stop_advertising / begin again */
    ble_server_begin_advertising();
    T(ble_server_is_advertising());
    ble_server_stop_advertising(false);
    T(!ble_server_is_advertising());
    /* SYNC 14aa2e13: decrypted provision_v2 on a confirmed session (upstream ble_server.c dispatch, ported block).
     * TEST-ONLY placeholder strings below; none is a real credential. */
    {
#define PV2 "{\"action\":\"provision_v2\",\"ssid\":\"net\",\"password\":\"pw-placeholder\","
#define TOK "\"access_token\":\"acc-placeholder\",\"refresh_token\":\"ref-placeholder\",\"token_type\":\"device\""
        ble_server_begin_advertising();
        ev(HL_BLE_EV_CONNECT, 0, 0);
        ev(HL_BLE_EV_SUBSCRIBE, 0, 1);
        fake_session = 1;
        /* accepted: every field reaches on_provision once, with the session generation; no proxy object -> NULL */
        T(!strcmp(dec(PV2 TOK ",\"api_url_v2\":\"https://api.muse.ai\",\"noise_host\":\"hatch.metaaivm.com\"}"), ""));
        T(prov_calls == 1 && !strcmp(prov.ssid, "net") && !strcmp(prov.password, "pw-placeholder")
          && !strcmp(prov.access, "acc-placeholder") && !strcmp(prov.refresh, "ref-placeholder")
          && !strcmp(prov.api2, "https://api.muse.ai") && !strcmp(prov.noise, "hatch.metaaivm.com")
          && !strcmp(prov.api, "") && prov.proxy_null && prov.gen == 77);
        /* SYNC 093f5309: no "auth" -> UNKNOWN (the device works the kind out), no preferred_vm_id -> "", and never
         * a device key on this build (CONFIG_HOMEHUB_DEVICE_KEY_AUTH off) */
        T(prov.auth == WIFI_KNOWN_AUTH_UNKNOWN && !strcmp(prov.vm, "") && prov.key_null);
        /* "auth" and "preferred_vm_id" reach on_provision; device-key fields are ignored, as upstream with the option off */
        T(!strcmp(dec(PV2 TOK ",\"auth\":\"sae\",\"preferred_vm_id\":\"vm-abc123\",\"device_key\":\"AAAA\"}"), ""));
        T(prov_calls == 2 && prov.auth == WIFI_KNOWN_AUTH_SAE && !strcmp(prov.vm, "vm-abc123") && prov.key_null);
        /* a kind this firmware does not know still reaches on_provision (which answers wifi_failed), as UNSUPPORTED;
         * a preferred_vm_id that is not a VM id is only a hint and is dropped */
        T(!strcmp(dec(PV2 TOK ",\"auth\":\"wep\",\"preferred_vm_id\":\"has space\"}"), ""));
        T(prov_calls == 3 && prov.auth == WIFI_KNOWN_AUTH_UNSUPPORTED && !strcmp(prov.vm, ""));
        T(!strcmp(dec(PV2 TOK ",\"auth\":7}"), "") && prov_calls == 4 && prov.auth == WIFI_KNOWN_AUTH_UNSUPPORTED);
        /* an open network: the password is a string that may be empty (was refused before this sync) */
        T(!strcmp(dec("{\"action\":\"provision_v2\",\"ssid\":\"cafe\",\"password\":\"\",\"auth\":\"open\"," TOK "}"), ""));
        T(prov_calls == 5 && !strcmp(prov.ssid, "cafe") && !strcmp(prov.password, "") && prov.auth == WIFI_KNOWN_AUTH_OPEN);
        /* ... but a password that is not there at all is still refused */
        T(!strcmp(dec("{\"action\":\"provision_v2\",\"ssid\":\"cafe\"," TOK "}"), "error_missing_credentials"));
        /* #601: a status with a reason is sealed with it; one without carries none */
        /* (the pairing stub seals nothing, so the send itself reports false; what is checked is what reaches the
         * sealing call) */
        (void)ble_server_send_pairing_status_reason("wifi_failed", "wrong_password", 77);
        T(!strcmp(g_enc_status, "wifi_failed") && !strcmp(g_enc_reason, "wrong_password"));
        (void)ble_server_send_pairing_status("wifi_connecting", 77);
        T(!strcmp(g_enc_status, "wifi_connecting") && !strcmp(g_enc_reason, "(null)"));
        g_enc_status[0] = 0;
        T(!ble_server_send_pairing_status_reason("wifi_failed", "timeout", 0) && !g_enc_status[0]); /* generation 0: not sent */
        /* token pair rules (upstream contract: device token type + non-empty refresh token) */
        T(!strcmp(dec(PV2 "\"access_token\":\"a\",\"refresh_token\":\"r\",\"token_type\":\"user\"}"),
                  "error_missing_credentials"));
        T(!strcmp(dec(PV2 "\"access_token\":\"a\",\"refresh_token\":\"\",\"token_type\":\"device\"}"),
                  "error_missing_credentials"));
        T(!strcmp(dec(PV2 "\"access_token\":\"a\",\"token_type\":\"device\"}"), "error_missing_credentials"));
        /* Home Link needs Wi-Fi (LINK_WIFI_REQUIRED): no token-only provisioning */
        T(!strcmp(dec("{\"action\":\"provision_v2\"," TOK "}"), "error_missing_credentials"));
        T(!strcmp(dec("{\"action\":\"provision_v2\",\"ssid\":\"\",\"password\":\"\"," TOK "}"),
                  "error_missing_credentials"));
        /* #505 host allowlist: exact strings only */
        T(!strcmp(dec(PV2 TOK ",\"api_url_v2\":\"https://api.muse.ai.evil.example\"}"), "error_invalid_host"));
        T(!strcmp(dec(PV2 TOK ",\"api_url\":\"http://api.muse.ai\"}"), "error_invalid_host"));
        T(!strcmp(dec(PV2 TOK ",\"noise_host\":\"evil.example\"}"), "error_invalid_host"));
        T(!strcmp(dec(PV2 TOK ",\"api_url_v2\":\"https://api.muse.ai/\"}"), "error_invalid_host"));
        /* #437 proxy: this port has no proxy transport, so any proxy that is not \"off\" is refused; malformed too */
        T(!strcmp(dec(PV2 TOK ",\"proxy\":{\"type\":\"http\",\"host\":\"10.0.0.1\",\"port\":8080}}"),
                  "error_invalid_proxy"));
        T(!strcmp(dec(PV2 TOK ",\"proxy\":42}"), "error_invalid_proxy"));
        T(prov_calls == 5); /* none of the refused commands reached on_provision */
        /* an action that is not a setup action stays unknown under the session */
        T(!strcmp(dec("{\"action\":\"nope\"}"), "error_unknown_action"));
        fake_session = 0;
        ev(HL_BLE_EV_DISCONNECT, 0x13, 0);
        ble_server_stop_advertising(false);
        T(!ble_server_is_advertising());
#undef PV2
#undef TOK
    }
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
