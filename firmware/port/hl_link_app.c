/*
 * HomeLink-616 P5.1: the setup/pairing part of upstream esp32/main/app.c @4268880, on the ported ble_server +
 * the unmodified upstream link_pairing.c (community pairing, policy confirm_press).
 *
 * Kept from upstream app.c (same names, same order of operations):
 *   on_pairing_client_finished  send encrypted "confirm_required" FIRST, then arm the button, start 60 s timer
 *   on_button_short_press       link_pairing_confirm_active_session() -> notify_pairing_confirmed()
 *   notify_pairing_confirmed    encrypted "pairing_confirmed" (carries the SDK token), 120 s idle timer
 *   confirm_timeout_task / confirmed_idle_timeout_task   "pairing_confirm_timeout" + disconnect
 *   on_client_disconnected      back to advertising while unpaired
 *   on_get_device_info          plaintext device_info (model hatch_link, pairing_* fields)
 *   on_wifi_scan                encrypted wifi_scan_result from the cached scan (refresh in background)
 * Not here yet: on_provision (Wi-Fi join, token mint, VM connect) = P5.2. In P5.1 it only logs which fields came
 * (never values) and reports the upstream status for an unavailable stage.
 *
 * Board: SW1 = GPIO36 (BOOT strap; pressed = 1). A 20 ms poll task debounces it. `hl_pair confirm` is a TEST-ONLY
 * stand-in for the press (same function), so the board test can run unattended; remove for production.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "shell.h"
#include "mm.h"
#include "hl_heap_guard.h"

#define HL_CLOUD_TASK_STACK 12288u /* hl_cloud bench task: two TLS handshakes; ~6.7 KB measured free */

#include "cJSON.h"
#include "esp_log.h"
#include "ble_server.h"
#include "config_store.h"
#include "identity.h"
#include "link_pairing.h"
#include "pairing_transcript.h"
#include "wifi_mgr.h"
#include "wifi_known.h"
#include "vm_api.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "noise_control.h"
#include "esp_timer.h"
#include "vm_connect.h"
#include "hl_ble_server_ext.h"
#include "board_homelink.h"
#include "led_status.h"
#include "button.h"
#include "hl_ui.h"
#include "bl_sys.h"

#ifndef HL_FW_VERSION
#define HL_FW_VERSION "homelink616-p6.3"
#endif

static const char *TAG = "link.app";

// ---- P7.3: home-network tunnel + device.discover (PSRAM build only; upstream app.c, CONFIG_HOMEHUB_TUNNEL) -------
// Upstream line numbers are for esp32/main/app.c at the pinned commit. On the A2 build none of this is compiled.
#if CONFIG_HOMEHUB_TUNNEL
#include "lwip/ip4_addr.h"
#include "noise_tunnel.h"
#include "tunnel_netif.h"
#include "net_discovery.h"
#include "stack_monitor.h"

#define TUNNEL_IP_ESP  "10.42.0.1" /* upstream app.c 127-129 */
#define TUNNEL_NETMASK "255.255.255.0"
#define TUNNEL_GATEWAY "10.42.0.2"

static atomic_bool s_tun_link_up = ATOMIC_VAR_INIT(false); /* upstream s_ui_raw == "up" */

/* cJSON allocations (discovery results can reach 256 KB) come from PSRAM, with the main heap as fallback, so a
 * scan cannot empty OCRAM. Both kinds of block are released by free(). */
static void *hl_cjson_malloc(size_t n) {
    void *p = kmalloc(n, MM_FLAG_HEAP_PSRAM_0);
    return p ? p : malloc(n);
}

/* upstream app.c 253: lazily create the tunnel netif (enables NAPT); idempotent. */
static void tunnel_ensure_started(void) {
    static bool s_tunnel_started = false;
    if (s_tunnel_started) return;
    ip4_addr_t ip, mask, gw;
    ip4addr_aton(TUNNEL_IP_ESP, &ip);
    ip4addr_aton(TUNNEL_NETMASK, &mask);
    ip4addr_aton(TUNNEL_GATEWAY, &gw);
    if (tunnel_netif_start(&ip, &mask, &gw)) s_tunnel_started = true;
}

static cJSON *command_error(const char *code, const char *message) { /* upstream app.c command_error */
    cJSON *result = cJSON_CreateObject();
    cJSON *error = result ? cJSON_AddObjectToObject(result, "error") : NULL;
    if (!error || !cJSON_AddBoolToObject(result, "ok", false) || !cJSON_AddStringToObject(error, "code", code)
        || !cJSON_AddStringToObject(error, "message", message)) {
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}

typedef struct {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
    cJSON *params;
} discover_task_args_t;

/* upstream app.c 1521 discover_task, unchanged in behaviour. */
static void discover_task(void *arg) {
    discover_task_args_t *args = (discover_task_args_t *)arg;
    ESP_LOGI(TAG, "starting network discovery scan");
    cJSON *result = net_discovery_run(args->params);
    cJSON *wrapper = result ? cJSON_CreateObject() : NULL;
    if (!wrapper || !cJSON_AddBoolToObject(wrapper, "ok", true) || !cJSON_AddItemToObject(wrapper, "payload", result)) {
        ESP_LOGW(TAG, "network discovery ran out of memory");
        cJSON_Delete(wrapper);
        cJSON_Delete(result);
        wrapper = command_error("out_of_memory", "not enough memory for the discovery results");
    }
    noise_ctrl_send_command_result(args->session_generation, args->request_id, wrapper);
    if (args->params) cJSON_Delete(args->params);
    free(args);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

/* P7.4: device.list_vms / set_vm / reset_vm / unpair, defined after the setup-reset helpers further down.
 * Returns NULL when `command` is not one of them. */
static cJSON *hl_vm_command(const char *command, cJSON *params);

/* upstream app.c handle_control_command, reduced to the commands this board can serve (device.health and device.ota
 * are answered inside noise_control.cpp; display / camera / voice / sensors / BLE-central commands have no hardware
 * or no port here and fall through to "unsupported"). */
static cJSON *on_control_command(const char *command, cJSON *params, const char *request_id,
                                 noise_ctrl_session_generation_t session_generation) {
    cJSON *vm_result = hl_vm_command(command, params);
    if (vm_result) return vm_result;
    if (strcmp(command, "device.discover") == 0) {
        discover_task_args_t *args = calloc(1, sizeof(*args));
        if (!args) return command_error("out_of_memory", "failed to allocate");
        args->session_generation = session_generation;
        strncpy(args->request_id, request_id, sizeof(args->request_id) - 1);
        args->params = params ? cJSON_Duplicate(params, 1) : NULL;
        if (hl_task_create_guarded(discover_task, "discover", 8192, args, 4, NULL) != pdPASS) {
            if (args->params) cJSON_Delete(args->params);
            free(args);
            return command_error("out_of_memory", "failed to start task");
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);
    return command_error("unsupported", msg);
}

/* upstream app.c 2889 (heartbeat): the tunnel stream opens and resets independently of the control session, so the
 * netif link and the LED follow noise_tunnel_is_connected(). Called once a second from the supervisor loop. */
static void tunnel_reconcile(void) {
    if (!noise_ctrl_is_connected()) return;
    bool tun_up = noise_tunnel_is_connected();
    if (tun_up == atomic_load(&s_tun_link_up)) return;
    atomic_store(&s_tun_link_up, tun_up);
    tunnel_netif_set_link(tun_up);
    led_status_set_state(tun_up ? LED_STATE_WS_CONNECTED : LED_STATE_VM_OK);
    printf("[p7] tunnel %s\r\n", tun_up ? "up" : "down");
}

static void tunnel_link_down(void) {
    atomic_store(&s_tun_link_up, false);
    tunnel_netif_set_link(false);
}
#endif /* CONFIG_HOMEHUB_TUNNEL */

#define PAIRING_CONFIRM_WINDOW_MS   (60 * 1000)
#define PAIRING_CONFIRMED_IDLE_TIMEOUT_MS (120 * 1000)
#define MAX_SCAN_RESULTS 20

static SemaphoreHandle_t s_setup_window_lock;
static uint32_t s_confirm_generation = 0;
static uint32_t s_confirm_session_generation = 0;
static TaskHandle_t s_confirm_timeout_task = NULL;
static const char *s_setup_stage = "idle";
static bool s_inited;

static void setup_stage_set(const char *stage) {
    if (s_setup_stage != stage) {
        ESP_LOGI(TAG, "setup stage: %s -> %s", s_setup_stage, stage);
    }
    s_setup_stage = stage;
}

static void setup_window_lock_take(void) {
    if (s_setup_window_lock) xSemaphoreTake(s_setup_window_lock, portMAX_DELAY);
}

static void setup_window_lock_give(void) {
    if (s_setup_window_lock) xSemaphoreGive(s_setup_window_lock);
}

static uint32_t advance_confirm_generation_locked(void) {
    if (s_confirm_timeout_task) {
        // The waiter owns no resources until it clears this handle under
        // the same lock after its delay.
        vTaskDelete(s_confirm_timeout_task);
        s_confirm_timeout_task = NULL;
    }
    return ++s_confirm_generation;
}

static BaseType_t start_confirm_timeout(TaskFunction_t task, const char *name,
                                        uint32_t generation, uint32_t session_generation) {
    setup_window_lock_take();
    BaseType_t rc = pdPASS;
    if (s_confirm_generation == generation
        && link_pairing_session_is_current(session_generation)) {
        s_confirm_session_generation = session_generation;
        /* Upstream passes 4096 BYTES to ESP-IDF xTaskCreate; vanilla FreeRTOS takes words. */
        rc = xTaskCreate(task, name, 4096 / sizeof(StackType_t), (void *)(uintptr_t)generation, 4,
                         &s_confirm_timeout_task);
    }
    setup_window_lock_give();
    return rc;
}

// ---- Confirmation (upstream app.c 1991-2102) ---------------------------------

static void confirm_timeout_task(void *arg) {
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(PAIRING_CONFIRM_WINDOW_MS));

    setup_window_lock_take();
    bool current = s_confirm_generation == generation;
    uint32_t session_generation = current ? s_confirm_session_generation : 0;
    if (current) s_confirm_timeout_task = NULL;
    current = current && link_pairing_session_is_current(session_generation);
    setup_window_lock_give();

    if (current) {
        ESP_LOGW(TAG, "pairing confirmation timed out");
        ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
        vTaskDelay(pdMS_TO_TICKS(100));
        ble_server_disconnect_pairing_session(session_generation);
    }
    vTaskDelete(NULL);
}

static void confirmed_idle_timeout_task(void *arg) {
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(PAIRING_CONFIRMED_IDLE_TIMEOUT_MS));

    setup_window_lock_take();
    bool current = s_confirm_generation == generation;
    uint32_t session_generation = current ? s_confirm_session_generation : 0;
    if (current) s_confirm_timeout_task = NULL;
    current = current && link_pairing_session_is_current(session_generation)
              && !link_pairing_provisioning_session_valid(0);
    setup_window_lock_give();

    if (current) {
        ESP_LOGW(TAG, "confirmed pairing session timed out before provisioning");
        ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
        vTaskDelay(pdMS_TO_TICKS(100));
        ble_server_disconnect_pairing_session(session_generation);
    }
    vTaskDelete(NULL);
}

static void notify_pairing_confirmed(uint32_t session_generation) {
    // Serialize the short UI update with disconnect cleanup, but release this
    // lock before notifications: sending their BLE chunks can take seconds.
    setup_window_lock_take();
    if (!link_pairing_session_is_current(session_generation)
        || !ble_server_has_connection() || !link_pairing_session_confirmed()
        || link_pairing_provisioning_session_valid(0)) {
        setup_window_lock_give();
        return;
    }
    uint32_t generation = advance_confirm_generation_locked();
    setup_stage_set("confirmed");
    led_status_set_state(LED_STATE_WIFI_CONNECTING); /* upstream app.c 2050 */
    setup_window_lock_give();
    if (start_confirm_timeout(confirmed_idle_timeout_task, "pair_idle_to", generation,
                              session_generation) != pdPASS) {
        ESP_LOGE(TAG, "failed to start confirmed-session idle timer");
        ble_server_send_pairing_status("error_pairing_unavailable", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
        return;
    }
    if (!ble_server_send_pairing_status("pairing_confirmed", session_generation)) {
        ble_server_disconnect_pairing_session(session_generation);
    }
}

static void on_pairing_client_finished(uint32_t session_generation) {
    if (!link_pairing_session_is_current(session_generation)) return;
    if (!ble_server_has_connection() || !link_pairing_confirmation_required()) return;

    // Emit the required prompt before arming the button. An early press must
    // not make pairing_confirmed overtake the record mobile expects first.
    if (!ble_server_send_pairing_status("confirm_required", session_generation)) {
        ble_server_disconnect_pairing_session(session_generation);
        return;
    }
    setup_window_lock_take();
    if (!link_pairing_arm_confirmation(session_generation)) {
        setup_window_lock_give();
        return;
    }
    uint32_t generation = advance_confirm_generation_locked();
    setup_stage_set("confirm");
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED); /* upstream app.c 2082 */
    setup_window_lock_give();
    printf("[p5] press SW1 (or `hl_pair confirm`) within %d s to confirm pairing\r\n",
           PAIRING_CONFIRM_WINDOW_MS / 1000);

    if (start_confirm_timeout(confirm_timeout_task, "pair_confirm_to", generation,
                              session_generation) != pdPASS) {
        ESP_LOGE(TAG, "failed to start pairing confirmation timer");
        ble_server_send_pairing_status("error_pairing_unavailable", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
    }
}

static void open_setup_window(const char *reason);

/* Upstream on_button_short_press (app.c 2199); factory test is not ported. */
static void on_button_short_press(const char *source) {
    if (link_pairing_confirmation_required()) {
        if (!ble_server_has_connection()) {
            ESP_LOGI(TAG, "%s ignored; no active BLE session", source);
            return;
        }
        uint32_t session_generation = link_pairing_confirm_active_session();
        if (session_generation) {
            notify_pairing_confirmed(session_generation);
            ESP_LOGI(TAG, "%s confirmed active pairing session", source);
        } else {
            ESP_LOGI(TAG, "%s ignored; confirmation not armed yet", source);
        }
        return;
    }
    if (!config_setup_complete()) {
        open_setup_window(source);
        return;
    }
    ESP_LOGI(TAG, "%s ignored; setup already complete", source);
}

// ---- Other callbacks ---------------------------------------------------------

static void on_client_connected(void) {
    printf("[p5] client connected (TX subscribed)\r\n");
    led_status_set_state(LED_STATE_BLE_CONNECTED); /* upstream app.c 2095 */
}

static void on_client_disconnected(void) {
    if (config_setup_complete()) return;

    setup_window_lock_take();
    advance_confirm_generation_locked();
    // Always fall back to advertising while unpaired.
    setup_stage_set("advertising");
    led_status_set_state(LED_STATE_BLE_ADVERTISING); /* upstream app.c 2112 */
    setup_window_lock_give();
    ble_server_begin_advertising();
    printf("[p5] client disconnected; heap %u\r\n", (unsigned)kfree_size(0));
}

static void on_get_device_info(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "type", "device_info");
    cJSON_AddStringToObject(root, "node_id", identity_node_id());
    cJSON_AddStringToObject(root, "version", HL_FW_VERSION);
    link_pairing_add_device_info(root);
    cJSON_AddStringToObject(root, "build_sha", "");
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        ble_server_send_chunked(json);
        free(json);
    }
}

static bool send_cached_scan_to_client(void) {
    uint32_t session_generation = link_pairing_session_generation();
    if (!link_pairing_session_confirmed()) return false;

    wifi_scan_entry_t *scan = calloc(MAX_SCAN_RESULTS, sizeof(*scan));
    if (!scan) return false;
    int n = wifi_mgr_get_cached_scan(scan, MAX_SCAN_RESULTS);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "wifi_scan_result");
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", scan[i].ssid);
        cJSON_AddNumberToObject(e, "rssi", scan[i].rssi);
        cJSON_AddBoolToObject(e, "secure", scan[i].auth_mode != 0);
        cJSON_AddItemToArray(arr, e);
    }
    free(scan);
    cJSON_AddItemToObject(root, "networks", arr);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return false;

    bool sent = ble_server_send_encrypted_json(json, session_generation);
    free(json);
    return sent;
}

static atomic_bool s_scan_running = ATOMIC_VAR_INIT(false);

static void scan_refresh_task(void *arg) {
    (void)arg;
    int total = wifi_mgr_scan_and_merge_cache();
    ESP_LOGI(TAG, "scan refresh complete: %d cached", total);
    if (total > 0) (void)send_cached_scan_to_client();
    atomic_store(&s_scan_running, false);
    vTaskDelete(NULL);
}

static void on_wifi_scan(void) {
    if (!send_cached_scan_to_client()) {
        ble_server_send_status("error_encryption_required");
        return;
    }
    // Upstream: return the current cache now and refresh in the background; the refreshed list follows.
    if (!atomic_exchange(&s_scan_running, true)) {
        if (xTaskCreate(scan_refresh_task, "scan_rfsh", 4096 / sizeof(StackType_t), NULL, 4, NULL) != pdPASS) {
            atomic_store(&s_scan_running, false);
            ESP_LOGW(TAG, "wifi scan refresh unavailable");
        }
    }
}

// ---- P5.2: provisioning = Wi-Fi join + device token + VM list (upstream app.c 654-1259) -------------

#define WIFI_CONNECT_TIMEOUT_MS 60000
#define TOKEN_BUF_BYTES         2048
/* P5.2 milestone: there is no Noise control channel yet (P5.3). With this set, a provision whose device token
 * fetches the VM list successfully is reported auth_ok and committed (the app finishes setup; the Muse shows
 * the gadget offline until P5.3). Upstream instead requires connect_vm_target() to start the Noise session. */
/* P5.3: setup completes only after the Noise control session is started (upstream order). */

static SemaphoreHandle_t s_operation_gate;
static SemaphoreHandle_t s_auth_lock;
static bool s_sdk_token_report_attempted;

static void auth_lock_take(void) { if (s_auth_lock) xSemaphoreTake(s_auth_lock, portMAX_DELAY); }
static void auth_lock_give(void) { if (s_auth_lock) xSemaphoreGive(s_auth_lock); }

static bool operation_gate_take(TickType_t wait_ticks, const char *operation) {
    if (s_operation_gate && xSemaphoreTake(s_operation_gate, wait_ticks) == pdTRUE) return true;
    ESP_LOGW(TAG, "%s blocked; another setup operation is active", operation);
    return false;
}
static void operation_gate_give(void) { if (s_operation_gate) xSemaphoreGive(s_operation_gate); }

static char *load_token_unlocked(const char *key) {
    char *buf = calloc(1, TOKEN_BUF_BYTES);
    if (!buf) return NULL;
    if (!config_get_str(key, buf, TOKEN_BUF_BYTES)) {
        free(buf);
        return NULL;
    }
    return buf;
}

static char *load_token(const char *key) {
    auth_lock_take();
    char *token = load_token_unlocked(key);
    auth_lock_give();
    return token;
}

static bool store_token_pair_unlocked(const char *access_token, const char *refresh_token) {
    if (!access_token || !*access_token || !refresh_token || !*refresh_token) return false;
    bool ok = config_set_str("refresh_token", refresh_token);
    ok = config_set_str("access_token", access_token) && ok;
    config_erase_key("auth_token");  // legacy key from early Link firmware
    if (!ok) {
        config_erase_key("access_token");
        config_erase_key("refresh_token");
    }
    return ok;
}

static void store_pairing_username_unlocked(const char *username) {
    if (username && *username) config_set_str("username", username);
    else config_erase_key("username");
}

static void handle_token_revoked_unlocked(const char *context) {
    ESP_LOGW(TAG, "%s: device credentials rejected; clearing pairing", context);
    if (!config_clear_pairing()) ESP_LOGE(TAG, "%s: pairing credential deletion could not be verified", context);
    led_status_set_state(LED_STATE_ERROR); /* upstream defer_token_revocation_reset, app.c 779 */
}

static bool mint_and_store_device_tokens_unlocked(const char *source_token, const char *username) {
    vm_device_tokens_t tokens = {0};
    int rc = vm_api_mint_device_token(source_token, identity_node_id(), &tokens);
    if (rc == 0) {
        bool ok = store_token_pair_unlocked(tokens.access_token, tokens.refresh_token);
        if (ok && username) store_pairing_username_unlocked(username);
        vm_device_tokens_free(&tokens);
        return ok;
    }
    vm_device_tokens_free(&tokens);
    if (rc == VM_API_ERR_AUTH) handle_token_revoked_unlocked("device token mint");
    else ESP_LOGW(TAG, "device token mint failed");
    return false;
}

static bool accept_pairing_credentials(const char *access_token, const char *refresh_token, const char *username) {
    if (!access_token || !*access_token) return false;
    auth_lock_take();
    bool ok = false;
    if (refresh_token && *refresh_token) {
        ok = store_token_pair_unlocked(access_token, refresh_token);
        if (ok) store_pairing_username_unlocked(username);
    } else if (!wifi_mgr_is_connected()) {
        ESP_LOGW(TAG, "cannot mint device token before WiFi is connected");
    } else {
        ESP_LOGI(TAG, "no refresh_token supplied; minting device token pair");
        ok = mint_and_store_device_tokens_unlocked(access_token, username);
    }
    auth_lock_give();
    return ok;
}

/* Upstream ensure_access_token_ready_with_gate_held() minus the legacy auth_token migration and the 30-day
 * proactive timer (both need uptime bookkeeping that P6 adds). Kept: mint when only an access token exists,
 * refresh once to report the SDK token, refresh on rejection via the refresh-token leg only. */
static bool ensure_access_token_ready_with_gate_held(bool access_token_rejected, bool allow_stale_on_refresh_failure) {
    auth_lock_take();
    bool ok = false;
    char *access = load_token_unlocked("access_token");
    char *refresh = NULL;
    if (!access) goto done;
    refresh = load_token_unlocked("refresh_token");
    if (!refresh) {
        ESP_LOGI(TAG, "access_token has no refresh_token; minting device pair");
        ok = mint_and_store_device_tokens_unlocked(access, NULL);
        goto done;
    }
    bool sdk_token_report_due = identity_sdk_token() && !s_sdk_token_report_attempted;
    if (!access_token_rejected && !sdk_token_report_due) {
        ok = true;
        goto done;
    }
    if (sdk_token_report_due && !access_token_rejected) ESP_LOGI(TAG, "refreshing device token to report the SDK token");
    if (sdk_token_report_due) s_sdk_token_report_attempted = true;
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    int rc = vm_api_refresh_device_token(NULL, refresh, identity_node_id(), &tokens, &method);
    if (rc == 0) {
        ok = store_token_pair_unlocked(tokens.access_token, tokens.refresh_token);
        vm_device_tokens_free(&tokens);
        ESP_LOGI(TAG, "device token refresh stored (method=%d)", (int)method);
        goto done;
    }
    vm_device_tokens_free(&tokens);
    if (rc == VM_API_ERR_AUTH && !allow_stale_on_refresh_failure) {
        handle_token_revoked_unlocked("device token refresh");
        ok = false;
        goto done;
    }
    ESP_LOGW(TAG, "device token refresh %s; keeping stored token", rc == VM_API_ERR_AUTH ? "rejected" : "failed");
    ok = allow_stale_on_refresh_failure;
done:
    free(access);
    free(refresh);
    auth_lock_give();
    return ok;
}

static int fetch_vms_with_refresh_with_gate_held(vm_info_t *vms, int max) {
    if (!ensure_access_token_ready_with_gate_held(false, true)) return VM_API_ERR_FAILED;
    char *access = load_token("access_token");
    if (!access) return VM_API_ERR_FAILED;
    int count = vm_api_fetch_vms(access, vms, max);
    free(access);
    if (count != VM_API_ERR_AUTH) return count;
    ESP_LOGW(TAG, "VM fetch rejected token; forcing refresh");
    if (!ensure_access_token_ready_with_gate_held(true, false)) return VM_API_ERR_AUTH;
    access = load_token("access_token");
    if (!access) return VM_API_ERR_FAILED;
    count = vm_api_fetch_vms(access, vms, max);
    free(access);
    if (count == VM_API_ERR_AUTH) {
        ESP_LOGW(TAG, "VM fetch still rejected after refresh; leaving pairing intact");
    }
    return count;
}

static void log_vms(const vm_info_t *vms, int count) {
    for (int i = 0; i < count; i++) {
        /* names/ids are not secrets; tokens are never printed */
        printf("[p5] vm %d: name=%s id=%s default=%d token_len=%u\r\n", i, vms[i].vm_name ? vms[i].vm_name : "",
               vms[i].vm_id ? vms[i].vm_id : "-", vms[i].is_default,
               (unsigned)(vms[i].vm_auth_token ? strlen(vms[i].vm_auth_token) : 0));
    }
}

// ---- P5.3: Noise control session (upstream app.c connect_vm_target / connect_preferred_vm_with_gate_held) ----

static char s_wifi_ssid_now[33];

static void note_wifi_ssid(const char *ssid) {
    snprintf(s_wifi_ssid_now, sizeof(s_wifi_ssid_now), "%s", ssid ? ssid : "");
}

static bool connect_vm_target(const vm_info_t *target) {
    // vm_connect_params() owns the whole admission decision (upstream vm_connect.h).
    char vm_id[128];
    const char *auth_token = NULL;
    if (!vm_connect_params(target, vm_id, sizeof(vm_id), &auth_token)) {
        ESP_LOGE(TAG, "no usable vm_id/token for VM entry");
        return false;
    }
    const char *network_ssid = s_wifi_ssid_now[0] ? s_wifi_ssid_now : NULL;
    bool ctrl_started = noise_ctrl_connect(vm_id, auth_token, network_ssid);
    if (!ctrl_started) {
        ESP_LOGE(TAG, "noise control start failed for %s", target->vm_url ? target->vm_url : "?");
        return false;
    }
    ESP_LOGI(TAG, "connecting to VM %s", vm_id);
    return true;
}

static bool connect_preferred_vm_with_gate_held(uint32_t session_generation) {
    vm_info_t vms[VM_API_MAX_VMS];
    memset(vms, 0, sizeof(vms));
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    printf("[p5] fetch_vms -> %d\r\n", count);
    if (count <= 0) return false;
    log_vms(vms, count);
    if (session_generation != 0 && !link_pairing_provisioning_session_valid(session_generation)) {
        vm_list_free(vms, count);
        return false;
    }
    char preferred[256] = {0};
    config_get_str("vm_url", preferred, sizeof(preferred));
    const vm_info_t *target = NULL;
    if (preferred[0]) target = vm_find_by_url(vms, count, preferred);
    if (!target) target = vm_find_default(vms, count);
    if (!target) {
        vm_list_free(vms, count);
        return false;
    }
    const char *name = (target->vm_name && *target->vm_name) ? target->vm_name : target->vm_url;
    ESP_LOGI(TAG, "connecting to VM %s", name ? name : "?");
    bool ok = connect_vm_target(target);
    vm_list_free(vms, count);
    return ok;
}

// VM credential refresh on ws_auth_failed / ws_refresh_needed (upstream schedule_vm_auth_refresh, simplified:
// one task at a time, at most every 60 s; the 30-day proactive refresh is P6).
static atomic_bool s_vm_refresh_pending = ATOMIC_VAR_INIT(false);
static int64_t s_last_vm_refresh_us;

static void vm_auth_refresh_task(void *arg) {
    (void)arg;
    if (operation_gate_take(pdMS_TO_TICKS(30000), "VM credential refresh")) {
        /* P5.4.3: never run the refresh TLS next to a Noise session. Both need ~17 KB+ of heap at once and the
         * board has room for one: on 2026-11-02 the session came up while the refresh was mid-retry and the
         * refresh TLS failed with "Failed to allocate 16717 bytes". So:
         *  - session already connected (it recovered on the old credentials) -> nothing to refresh;
         *  - otherwise stop the Noise retry loop first, refresh, and on failure restart it on the old
         *    credentials so the device keeps retrying exactly as before. */
        if (noise_ctrl_is_connected()) {
            printf("[p5] VM credential refresh skipped: control session already connected\r\n");
        } else {
            noise_ctrl_disconnect();
            bool ok = connect_preferred_vm_with_gate_held(0);
            ESP_LOGI(TAG, "VM credential refresh %s", ok ? "restarted the control session" : "failed");
            if (!ok) {
                bool again = noise_ctrl_reconnect(s_wifi_ssid_now[0] ? s_wifi_ssid_now : NULL);
                printf("[p5] VM credential refresh failed: control session %s on old credentials\r\n",
                       again ? "restarted" : "NOT restarted (supervisor will retry)");
            }
        }
        operation_gate_give();
    }
    atomic_store(&s_vm_refresh_pending, false);
    vTaskDelete(NULL);
}

static void schedule_vm_auth_refresh(void) {
    int64_t now = esp_timer_get_time();
    if (s_last_vm_refresh_us && now - s_last_vm_refresh_us < 60LL * 1000000) return;
    if (atomic_exchange(&s_vm_refresh_pending, true)) return;
    s_last_vm_refresh_us = now;
    /* Guarded: created while the session is still up, when OCRAM is tightest. A refusal clears the pending flag
     * below; the next ws_refresh_needed (>= 60 s later) schedules it again. */
    if (hl_task_create_guarded(vm_auth_refresh_task, "vm_auth_rfsh", 8192, NULL, 4, NULL) != pdPASS) {
        atomic_store(&s_vm_refresh_pending, false);
        ESP_LOGE(TAG, "failed to start VM credential refresh task");
    }
}

static bool reset_setup_from_control(const char *source);

/* Upstream app.c 2447: wait 300 ms, then the SAME reset as a long press (reset_setup_from_control: verified erase +
 * restart). p6.2 board 2026-11-06: the old P5 version only cleared the config and showed purple - no restart, so BLE
 * never advertised again and the device could not be re-paired without a power cycle. */
static void ws_unpaired_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300));
    printf("[p6] server unpaired this device (node.unpaired)\r\n");
    reset_setup_from_control("server unpair (node.unpaired)");
    vTaskDelete(NULL); /* only reached if the reset was refused (gate busy / storage error -> red LED) */
}

static void on_ws_control_status(const char *status) {
    ble_server_send_status(status);
    printf("[p5] control session: %s\r\n", status);
    if (strcmp(status, "ws_connected") == 0) {
#if CONFIG_HOMEHUB_TUNNEL
        /* upstream app.c 2461: control is up, the tunnel stream opens separately -> yellow until it is really up
         * (tunnel_reconcile turns it green). Bring up the tunnel netif (idempotent, enables NAPT). */
        led_status_set_state(LED_STATE_VM_OK);
        tunnel_ensure_started();
#else
        led_status_set_state(LED_STATE_WS_CONNECTED); /* upstream app.c 2469 (no-tunnel build) */
#endif
    } else if (strcmp(status, "ws_disconnected") == 0) {
        led_status_set_state(LED_STATE_WS_DISCONNECTED); /* upstream app.c 2478 */
#if CONFIG_HOMEHUB_TUNNEL
        tunnel_link_down(); /* upstream app.c 2479 */
#endif
    } else if (strcmp(status, "ws_unpaired") == 0) {
        // Runs on the Noise task: noise_ctrl_disconnect() must not be called from it.
        if (xTaskCreate(ws_unpaired_task, "ws_unpair", 4096 / sizeof(StackType_t), NULL, 4, NULL) != pdPASS) {
            ESP_LOGE(TAG, "server unpair worker unavailable");
        }
    } else if (strcmp(status, "ws_auth_failed") == 0 || strcmp(status, "ws_refresh_needed") == 0) {
        led_status_set_state(LED_STATE_WS_DISCONNECTED); /* upstream app.c 2498 */
#if CONFIG_HOMEHUB_TUNNEL
        tunnel_link_down(); /* upstream app.c 2499 */
#endif
        ESP_LOGW(TAG, "control WebSocket needs fresh VM credentials: %s", status);
        schedule_vm_auth_refresh();
    }
}

static bool setup_wipe_to_clean(void) {
    vm_api_set_base_url(NULL);
    auth_lock_take();
    bool cleared = config_clear_setup();
    auth_lock_give();
    if (!cleared) ESP_LOGE(TAG, "setup credential deletion could not be verified");
    /* Upstream also disconnects Wi-Fi here. The bench board keeps its Wi-Fi so the test host can reach it. */
    return cleared;
}

static void setup_fail_for_session(const char *stage, const char *status, uint32_t session_generation) {
    ESP_LOGW(TAG, "pairing failed at stage '%s' (%s); wiping partial state for clean re-pair", stage, status);
    bool cleared = setup_wipe_to_clean();
    const char *reported_status = cleared ? status : "error_storage";
    setup_window_lock_take();
    if (session_generation != 0 && !link_pairing_session_is_current(session_generation)) {
        setup_window_lock_give();
        return;
    }
    setup_stage_set("failed");
    led_status_set_state(LED_STATE_ERROR); /* upstream app.c 627 */
    setup_window_lock_give();
    if (session_generation != 0) ble_server_send_pairing_status(reported_status, session_generation);
    else ble_server_send_status(reported_status);
    if (strcmp(stage, "wifi") == 0) {
        setup_window_lock_take();
        if (!link_pairing_extend_provisioning_deadline(session_generation)) {
            setup_window_lock_give();
            return;
        }
        uint32_t generation = advance_confirm_generation_locked();
        setup_window_lock_give();
        start_confirm_timeout(confirmed_idle_timeout_task, "pair_idle_to", generation,
                              session_generation != 0 ? session_generation : link_pairing_session_generation());
    } else if (session_generation != 0) {
        ble_server_disconnect_pairing_session(session_generation);
    } else {
        link_pairing_reset();
        ble_server_delayed_disconnect(500);
    }
}

static bool require_provisioning_pairing_session(uint32_t session_generation) {
    if (link_pairing_provisioning_session_valid(session_generation)) return true;
    setup_fail_for_session("pairing", "auth_failed", session_generation);
    return false;
}

static void shutdown_ble_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    ble_server_stop_advertising(false); /* upstream non-companion build: full shutdown; bench keeps the stack */
    vTaskDelete(NULL);
}

static bool complete_setup_and_stop_ble(const char *reason, uint32_t session_generation) {
    if (session_generation != 0) {
        if (!link_pairing_commit_provisioning(session_generation, config_mark_setup_complete)) return false;
    } else if (!config_mark_setup_complete()) {
        ESP_LOGW(TAG, "failed to mark setup complete");
    }
    setup_window_lock_take();
    advance_confirm_generation_locked();
    setup_window_lock_give();
    ESP_LOGI(TAG, "setup complete via %s; stopping BLE advertising", reason);
    if (xTaskCreate(shutdown_ble_task, "ble_stop", 4096 / sizeof(StackType_t), NULL, 4, NULL) != pdPASS) {
        ble_server_stop_advertising(false);
    }
    return true;
}

static void remember_joined_wifi(const char *ssid, const char *password) {
    if (!wifi_known_remember(ssid, password, !wifi_mgr_cached_scan_has(ssid))) {
        ESP_LOGW(TAG, "failed to save wifi network");
    }
}

static void heap_note(const char *label) {
    printf("[p5] heap %s: %u free, %u min, ocram_largest %u, wram_largest %u\r\n", label, (unsigned)kfree_size(0),
           (unsigned)heap_caps_get_minimum_free_size(0), (unsigned)hl_heap_ocram_largest(),
           (unsigned)hl_heap_wram_largest());
}

static void on_provision(const char *ssid, const char *password, const char *access_token,
                         const char *refresh_token, const char *username, const char *ota_url, bool ota_force,
                         const char *api_url, const char *api_url_v2, const char *noise_host,
                         uint32_t session_generation) {
    (void)ota_force;
    if (session_generation == 0) return;
    printf("[p5] provision_v2 (gen %lu): ssid=%s pw=%s access=%s refresh=%s user=%s ota=%s api=%s api2=%s noise=%s\r\n",
           (unsigned long)session_generation, ssid && *ssid ? "set" : "-", password && *password ? "set" : "-",
           access_token && *access_token ? "set" : "-", refresh_token && *refresh_token ? "set" : "-",
           username && *username ? "set" : "-", ota_url && *ota_url ? "set" : "-", api_url && *api_url ? "set" : "-",
           api_url_v2 && *api_url_v2 ? "set" : "-", noise_host && *noise_host ? "set" : "-");
    if (!operation_gate_take(0, "BLE provision")) {
        ble_server_send_pairing_status("error_operation_in_progress", session_generation);
        return;
    }
    heap_note("at provision");
    if (!link_pairing_provisioning_session_valid(session_generation)) goto done;

    setup_stage_set("wifi");
    ble_server_send_pairing_status("wifi_connecting", session_generation);
    led_status_set_state(LED_STATE_WIFI_CONNECTING); /* upstream app.c 1187 */
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    if (!wifi_mgr_connect(ssid, password, WIFI_CONNECT_TIMEOUT_MS)) {
        setup_fail_for_session("wifi", "wifi_failed", session_generation);
        goto done;
    }
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ble_server_send_pairing_status("wifi_connected", session_generation);
    led_status_set_state(LED_STATE_WIFI_CONNECTED); /* upstream app.c 1198 */
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    remember_joined_wifi(ssid, password);
    note_wifi_ssid(ssid);
    config_erase_key("vm_url");

    bool api_saved = api_url && *api_url ? config_set_str("api_url", api_url) : config_erase_key("api_url");
    bool api_v2_saved = api_url_v2 && *api_url_v2 ? config_set_str("api_url_v2", api_url_v2)
                                                   : config_erase_key("api_url_v2");
    bool noise_saved = noise_host && *noise_host ? config_set_str("noise_host", noise_host)
                                                  : config_erase_key("noise_host");
    if (!api_saved || !api_v2_saved || !noise_saved) {
        setup_fail_for_session("storage", "error_storage", session_generation);
        goto done;
    }
    vm_api_set_base_url(api_url_v2);
    noise_ctrl_set_host(noise_host);

    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("auth");
    if (!accept_pairing_credentials(access_token, refresh_token, username)) {
        setup_fail_for_session("auth", "auth_failed", session_generation);
        goto done;
    }
    if (ota_url && *ota_url) ESP_LOGW(TAG, "ota_url ignored (OTA = P7)");

    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("vm");
    heap_note("before TLS");
    if (!connect_preferred_vm_with_gate_held(session_generation)) {
        heap_note("after TLS (fail)");
        setup_fail_for_session("vm", "auth_failed", session_generation);
        goto done;
    }
    heap_note("after fetch_vms (Noise session starting)");
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("done");
    ble_server_send_pairing_status("auth_ok", session_generation);
    /* upstream app.c 1244; the Noise session is already starting and may have reported ws_connected */
    hl_led_status_set_unless_connected(LED_STATE_AUTH_OK);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    if (!complete_setup_and_stop_ble("provision", session_generation)) {
        setup_fail_for_session("storage", "error_storage", session_generation);
        goto done;
    }
    printf("[p5] PROVISIONED: Wi-Fi + device token + VM list OK; Noise control session started\r\n");
done:
    operation_gate_give();
}

static void on_ota(const char *url, bool force) { (void)url; (void)force; ESP_LOGW(TAG, "OTA not supported"); }

static bool reset_setup_with_gate_held(const char *source);
static void open_setup_window(const char *reason);

/* Upstream on_unpair (app.c, BLE "unpair" action): verified reset WITHOUT a restart, then drop the BLE link (its
 * disconnect cleanup resumes advertising) or reopen the setup window. p6.3: the P5 version only cleared the config. */
static void on_unpair(void) {
    if (!operation_gate_take(0, "BLE unpair")) {
        ble_server_send_status("error_operation_in_progress");
        return;
    }
    if (!reset_setup_with_gate_held("BLE unpair")) {
        operation_gate_give();
        return;
    }
    printf("[p6] BLE unpair: setup cleared\r\n");
    if (ble_server_has_connection()) {
        ble_server_disconnect_client();
    } else {
        open_setup_window("BLE unpair");
    }
    operation_gate_give();
}

static const ble_callbacks_t s_cbs = {
    .on_provision = on_provision,
    .on_wifi_scan = on_wifi_scan,
    .on_ota = on_ota,
    .on_unpair = on_unpair,
    .on_get_device_info = on_get_device_info,
    .on_client_connected = on_client_connected,
    .on_client_disconnected = on_client_disconnected,
    .on_pairing_client_finished = on_pairing_client_finished,
};

// ---- SW1 (upstream button callbacks, app.c 2199-2229; classified on the hl_ui task, port/hl_ui.c) -----------

static void on_btn_short(void) { on_button_short_press("button short-press"); }

static void on_btn_double(void) { ESP_LOGI(TAG, "button double-press ignored"); }

/* Upstream setup_disconnect_to_clean (app.c 590): drop the VM session, endpoints and Wi-Fi before the erase. */
static void setup_disconnect_to_clean(void) {
    noise_ctrl_disconnect();
    vm_api_set_base_url(NULL);
    noise_ctrl_set_host(NULL);
    wifi_mgr_disconnect();
}

#define HL_RESET_GATE_WAIT_MS 15000 /* upstream waits forever; we give up (red) so the button stays usable */

/* Upstream reset_setup_from_control (app.c 1680) -> reset_setup_with_gate_held (1406) ->
 * finish_setup_reset_with_gate_held (1396) -> restart_after_setup_reset (1673). Runs on the hl_ui task (long press)
 * or on the ws_unpair worker (server unpair, p6.3).
 * The gate stays held until the reboot so no setup writer can recreate credentials after the verified erase. */
/* Upstream reset_setup_with_gate_held (app.c 1406) + finish_setup_reset_with_gate_held (1396): verified erase, purple,
 * "unpaired" to the phone, pairing session reset. Caller holds the operation gate. */
static bool reset_setup_with_gate_held(const char *source) {
    ESP_LOGI(TAG, "%s - reset setup", source);
    setup_stage_set("reset");
    setup_disconnect_to_clean();
    auth_lock_take();
    bool cleared = config_clear_setup(); /* includes setup_complete and the saved Wi-Fi networks */
    auth_lock_give();
    if (!cleared) {
        ESP_LOGE(TAG, "%s - setup deletion failed; reset aborted", source);
        printf("[p6] %s: reset FAILED (storage)\r\n", source);
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        return false;
    }
    setup_window_lock_take();
    advance_confirm_generation_locked();
    setup_window_lock_give();
    led_status_set_state(LED_STATE_UNPAIRED);
    hl_ui_render_now(); /* on the hl_ui task the LED cannot redraw while we block: purple now */
    ble_server_send_status("unpaired");
    link_pairing_reset();
    return true;
}

static bool reset_setup_from_control(const char *source) {
    if (!operation_gate_take(pdMS_TO_TICKS(HL_RESET_GATE_WAIT_MS), source)) {
        ESP_LOGE(TAG, "%s could not acquire the setup operation gate", source);
        printf("[p6] %s: reset refused (operation in progress)\r\n", source);
        led_status_set_state(LED_STATE_ERROR);
        return false;
    }
    if (!reset_setup_with_gate_held(source)) {
        operation_gate_give();
        return false;
    }
    printf("[p6] %s: setup cleared; restarting (stack free %u B)\r\n", source,
           (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    /* SW1 is the BOOT strap: restarting while it is still held would enter the ROM download mode. */
    hl_ui_wait_button_released();
    vTaskDelay(pdMS_TO_TICKS(500)); /* upstream restart_task delay; lets the UART and the purple LED show */
    printf("[p6] %s: restart\r\n", source);
    vTaskDelay(pdMS_TO_TICKS(20));
    bl_sys_reset_por();
    return true;
}

static void on_btn_long(void) { reset_setup_from_control("button long-press"); }

// ---- P7.4: server commands device.list_vms / set_vm / reset_vm / unpair (upstream app.c 1614-1830) -------------
// PSRAM (B1) build only, like the rest of the command callback. Upstream's ui_set_status()/ui_set_vm() calls are
// dropped (no display); everything else follows upstream line by line.
#if CONFIG_HOMEHUB_TUNNEL
typedef enum { WS_CONTROL_SET_VM, WS_CONTROL_RESET_VM, WS_CONTROL_UNPAIR } ws_control_action_t;

typedef struct {
    ws_control_action_t action;
    char *url;
    bool setup_credentials_cleared;
} ws_control_args_t;

static const char *ws_control_action_name(ws_control_action_t action) {
    switch (action) {
        case WS_CONTROL_SET_VM: return "device.set_vm";
        case WS_CONTROL_RESET_VM: return "device.reset_vm";
        case WS_CONTROL_UNPAIR: return "device.unpair";
        default: return "unknown";
    }
}

static cJSON *command_ok_accepted(void) {
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddBoolToObject(result, "accepted", true);
    return result;
}

static void free_ws_control_args(ws_control_args_t *args) {
    if (!args) return;
    free(args->url);
    free(args);
}

static void vm_switch_failed(const char *why) {
    printf("[p7] vm switch failed: %s\r\n", why);
    ble_server_send_status("vm_failed");
    led_status_set_state(LED_STATE_ERROR);
}

/* upstream set_vm_with_gate_held (app.c 1356) */
static void set_vm_with_gate_held(const char *url) {
    ble_server_send_status("vm_switching");
    led_status_set_state(LED_STATE_VM_SWITCHING);
    vm_info_t vms[VM_API_MAX_VMS];
    memset(vms, 0, sizeof(vms));
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count <= 0) {
        vm_switch_failed("could not fetch the VM list");
        return;
    }
    const vm_info_t *target = vm_find_by_url(vms, count, url);
    if (!target) {
        ESP_LOGE(TAG, "VM not found: %s", url);
        vm_list_free(vms, count);
        vm_switch_failed("VM not in the list");
        return;
    }
    config_set_str("vm_url", url);
    if (!connect_vm_target(target)) {
        vm_list_free(vms, count);
        vm_switch_failed("connect failed");
        return;
    }
    vm_list_free(vms, count);
    printf("[p7] vm switched (device.set_vm)\r\n");
    ble_server_send_status("vm_ok");
    led_status_set_state(LED_STATE_VM_OK);
}

/* upstream reset_default_vm_with_gate_held (app.c 1694) */
static void reset_default_vm_with_gate_held(void) {
    config_erase_key("vm_url");
    ble_server_send_status("vm_switching");
    led_status_set_state(LED_STATE_VM_SWITCHING);
    if (connect_preferred_vm_with_gate_held(0)) {
        printf("[p7] vm reset to default (device.reset_vm)\r\n");
        ble_server_send_status("vm_ok");
        led_status_set_state(LED_STATE_VM_OK);
    } else {
        vm_switch_failed("connect to the default VM failed");
    }
}

/* upstream ws_control_task (app.c 1709). The 300 ms head start lets the "accepted" result leave on the session this
 * task is about to replace or close. */
static void ws_control_task(void *arg) {
    ws_control_args_t *args = (ws_control_args_t *)arg;
    bool release_operation_gate = true;
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "running server command: %s", ws_control_action_name(args->action));
    printf("[p7] server command: %s\r\n", ws_control_action_name(args->action));

    switch (args->action) {
        case WS_CONTROL_SET_VM:
            set_vm_with_gate_held(args->url);
            break;
        case WS_CONTROL_RESET_VM:
            reset_default_vm_with_gate_held();
            break;
        case WS_CONTROL_UNPAIR:
            if (args->setup_credentials_cleared) {
                /* upstream finish_precleared_setup_reset_with_gate_held (1665) + finish_setup_reset_with_gate_held
                 * (1396) + restart_after_setup_reset (1673). The credentials were already erased and read back in
                 * queue_ws_control(); the gate stays held until the restart. */
                ESP_LOGI(TAG, "server unpair - finish verified setup reset");
                setup_stage_set("reset");
                setup_disconnect_to_clean();
                setup_window_lock_take();
                advance_confirm_generation_locked();
                setup_window_lock_give();
                led_status_set_state(LED_STATE_UNPAIRED);
                ble_server_send_status("unpaired");
                link_pairing_reset();
                printf("[p7] device.unpair: setup cleared; restarting\r\n");
                hl_ui_wait_button_released(); /* SW1 is the BOOT strap (see reset_setup_from_control) */
                vTaskDelay(pdMS_TO_TICKS(500));
                bl_sys_reset_por();
                release_operation_gate = false;
            } else {
                ESP_LOGE(TAG, "server unpair worker missing verified deletion state");
            }
            break;
    }

    if (release_operation_gate) operation_gate_give();
    free_ws_control_args(args);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

/* upstream queue_ws_control (app.c 1741); takes ownership of `url`. */
static cJSON *queue_ws_control(ws_control_action_t action, char *url) {
    if (!operation_gate_take(0, ws_control_action_name(action))) {
        free(url);
        return command_error("busy", "another operation is active");
    }
    ws_control_args_t *args = calloc(1, sizeof(*args));
    if (!args) {
        operation_gate_give();
        free(url);
        return command_error("out_of_memory", "failed to allocate command");
    }
    args->action = action;
    args->url = url;

    /* The control result is the caller-visible success boundary: delete and read back the setup credentials before
     * answering ok/accepted (upstream clear_setup_credentials, app.c 573). */
    if (action == WS_CONTROL_UNPAIR) {
        auth_lock_take();
        bool cleared = config_clear_setup();
        auth_lock_give();
        if (!cleared) {
            ESP_LOGE(TAG, "setup credential deletion could not be verified");
            operation_gate_give();
            free_ws_control_args(args);
            return command_error("storage_error", "failed to clear setup credentials");
        }
        args->setup_credentials_cleared = true;
    }

    if (hl_task_create_guarded(ws_control_task, "ws_control", 8192, args, 4, NULL) != pdPASS) {
        bool cleared = args->setup_credentials_cleared;
        free_ws_control_args(args);
        if (cleared) {
            /* credentials are gone: keep the gate reserved and restart, as upstream does */
            printf("[p7] device.unpair: no worker; restarting now\r\n");
            vTaskDelay(pdMS_TO_TICKS(20));
            bl_sys_reset_por();
        } else {
            operation_gate_give();
        }
        return command_error("out_of_memory", "failed to start command task");
    }
    ESP_LOGI(TAG, "accepted server command: %s", ws_control_action_name(action));
    return command_ok_accepted();
}

/* upstream list_vms_command (app.c 1789): runs on the control-session task, as upstream. */
static cJSON *list_vms_command(void) {
    if (!operation_gate_take(0, "device.list_vms")) return command_error("busy", "another operation is active");
    vm_info_t vms[VM_API_MAX_VMS];
    memset(vms, 0, sizeof(vms));
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count <= 0) {
        operation_gate_give();
        return command_error("fetch_failed", "failed to fetch VMs");
    }
    char current_url[256] = {0};
    config_get_str("vm_url", current_url, sizeof(current_url));

    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "vm_url", vms[i].vm_url ? vms[i].vm_url : "");
        cJSON_AddStringToObject(item, "vm_name", vms[i].vm_name ? vms[i].vm_name : "");
        cJSON_AddBoolToObject(item, "is_default", vms[i].is_default);
        bool is_current = current_url[0] ? (vms[i].vm_url && strcmp(current_url, vms[i].vm_url) == 0)
                                         : vms[i].is_default;
        cJSON_AddBoolToObject(item, "is_current", is_current);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(result, "vms", arr);
    vm_list_free(vms, count);
    operation_gate_give();
    printf("[p7] device.list_vms -> %d\r\n", count);
    return result;
}

static cJSON *hl_vm_command(const char *command, cJSON *params) {
    if (strcmp(command, "device.list_vms") == 0) return list_vms_command();
    if (strcmp(command, "device.set_vm") == 0) {
        cJSON *item = params ? cJSON_GetObjectItem(params, "url") : NULL; /* upstream json_strdup_string */
        char *url = (cJSON_IsString(item) && item->valuestring && *item->valuestring) ? strdup(item->valuestring) : NULL;
        if (!url) return command_error("missing_param", "url is required");
        return queue_ws_control(WS_CONTROL_SET_VM, url);
    }
    if (strcmp(command, "device.reset_vm") == 0) return queue_ws_control(WS_CONTROL_RESET_VM, NULL);
    if (strcmp(command, "device.unpair") == 0) return queue_ws_control(WS_CONTROL_UNPAIR, NULL);
    return NULL;
}
#endif /* CONFIG_HOMEHUB_TUNNEL */


// ---- Boot: auto-reconnect a paired device / advertise an unpaired one (upstream app_main boot path) ----------
// Upstream order: validate saved setup (repair a half-written pair) -> restore endpoints -> if setup is complete,
// join a saved Wi-Fi and connect the leased VM with the stored device token (lazy refresh on 401); otherwise
// open BLE setup. Differences (bench-sized): saved networks are tried in saved order without upstream's
// channel-hint/scan ranking; a small supervisor retries Wi-Fi + VM connect with backoff while the control
// session is not running (upstream relies on its heartbeat loop and Wi-Fi manager for the same).
const ble_callbacks_t *hl_link_app_callbacks(void);
void hl_link_app_init(void);
extern volatile bool hl_wifi_fw_ready; // main.c: set once wifi_mgmr_init() has run

static bool join_saved_wifi(int timeout_ms) {
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return false;
    bool ok = false;
    int n = wifi_known_load(list);
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (int k = 0; k < n && !ok; k++) {
        int left = (int)((deadline - esp_timer_get_time()) / 1000);
        if (left < 3000) break;
        int share = left / (n - k);
        if (share < 15000) share = left < 15000 ? left : 15000;
        ESP_LOGI(TAG, "joining saved network %s", list->nets[k].ssid);
        ok = wifi_mgr_connect(list->nets[k].ssid, list->nets[k].password, share);
        if (ok) {
            note_wifi_ssid(list->nets[k].ssid);
            if (k > 0) wifi_known_remember(list->nets[k].ssid, list->nets[k].password, list->nets[k].hidden);
        } else {
            ESP_LOGW(TAG, "couldn't join %s", list->nets[k].ssid);
        }
    }
    if (n == 0) ESP_LOGW(TAG, "setup complete but no saved Wi-Fi network");
    wifi_known_wipe(list);
    free(list);
    return ok;
}

static atomic_bool s_cloud_conn_busy = ATOMIC_VAR_INIT(false);

static void cloud_conn_task(void *arg) {
    (void)arg;
    /* LEDs follow upstream's boot path (app.c 2801-2848). Retries with Wi-Fi already up skip the two Wi-Fi states
     * so a reconnect shows yellow (ws_disconnected) -> blue (auth ok) / red (failed), not a blue flash first. */
    bool was_joined = wifi_mgr_is_connected();
    if (!was_joined) hl_led_status_set_unless_connected(LED_STATE_WIFI_CONNECTING);
    bool joined = was_joined || join_saved_wifi(WIFI_CONNECT_TIMEOUT_MS);
    if (!was_joined) hl_led_status_set_unless_connected(joined ? LED_STATE_WIFI_CONNECTED : LED_STATE_ERROR);
    if (joined && config_is_provisioned() && !noise_ctrl_is_running()) {
        ESP_LOGI(TAG, "found device credentials, fetching leased VM");
        if (operation_gate_take(pdMS_TO_TICKS(10000), "boot VM connect")) {
            bool connected = false;
            /* P5.4.3: re-check under the gate - a credential refresh holding the gate may have just started
             * the session; fetching again here would run a second TLS next to it and restart it. */
            if (noise_ctrl_is_running()) {
                printf("[p5] auto-connect: control session already started\r\n");
                connected = true;
            } else {
                if (ensure_access_token_ready_with_gate_held(false, true)) {
                    connected = connect_preferred_vm_with_gate_held(0);
                }
                hl_led_status_set_unless_connected(connected ? LED_STATE_AUTH_OK : LED_STATE_ERROR);
            }
            printf("[p5] auto-connect: %s\r\n", connected ? "control session starting" : "VM connect failed (will retry)");
            operation_gate_give();
        }
    } else if (!joined) {
        printf("[p5] auto-connect: Wi-Fi not joined (will retry)\r\n");
    }
    printf("[p5] cloud_conn stack free %u B\r\n", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    atomic_store(&s_cloud_conn_busy, false);
    vTaskDelete(NULL);
}

static void start_cloud_conn(void) {
    if (atomic_exchange(&s_cloud_conn_busy, true)) return;
    /* 12 KB: two TLS handshakes (refresh + fetch_vms) run on this stack; 8 KB left only ~2 KB in P5.3.
     * Guarded (OCRAM check): a refusal takes the failure path below and the supervisor retries with backoff. */
    if (hl_task_create_guarded(cloud_conn_task, "cloud_conn", 12288, NULL, 5, NULL) != pdPASS) {
        atomic_store(&s_cloud_conn_busy, false);
        ESP_LOGE(TAG, "cloud_conn task create failed");
    }
}

/* Upstream enter_advertising_state (app.c 1981): always-on advertising while unpaired. */
static void enter_advertising_state(const char *reason) {
    if (config_setup_complete()) return;
    ESP_LOGI(TAG, "%s - advertising (always on while unpaired)", reason);
    setup_stage_set("advertising");
    led_status_set_state(LED_STATE_BLE_ADVERTISING);
    ble_server_begin_advertising();
}

/* Returns false when BLE could not be brought up. */
static bool start_ble_setup_server_if_needed(void) {
    if (ble_server_is_started()) return true;
    ble_server_start(identity_ble_name(), hl_link_app_callbacks());
    for (int i = 0; i < 300 && !ble_server_is_synced(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (!ble_server_is_synced()) {
        ESP_LOGE(TAG, "BLE did not sync; setup unavailable");
        led_status_set_state(LED_STATE_ERROR);
        return false;
    }
    return true;
}

static void start_ble_setup(void) {
    if (!start_ble_setup_server_if_needed()) return;
    enter_advertising_state("boot");
    ESP_LOGI(TAG, "BLE advertising as %s; press the button to confirm pairing", identity_ble_name());
}

/* Upstream open_setup_window (app.c 2189): no timeout upstream either. */
static void open_setup_window(const char *reason) {
    if (config_setup_complete()) {
        ESP_LOGI(TAG, "%s ignored; setup already complete", reason);
        return;
    }
    printf("[p6] %s: open setup window (BLE advertising)\r\n", reason);
    if (!start_ble_setup_server_if_needed()) return;
    enter_advertising_state(reason);
}

static void link_boot_task(void *arg) {
    (void)arg;
    while (!hl_wifi_fw_ready) vTaskDelay(pdMS_TO_TICKS(50));
    vTaskDelay(pdMS_TO_TICKS(200));
    hl_link_app_init();
    wifi_mgr_init();

    bool setup_complete = config_setup_complete();
    bool provisioned = config_is_provisioned();
    char probe_ssid[33] = {0};
    bool have_wifi = config_get_str("ssid", probe_ssid, sizeof(probe_ssid)) && probe_ssid[0];
    if (!setup_complete && provisioned && have_wifi) {
        setup_complete = config_mark_setup_complete(); // legacy pair predating the marker (upstream)
    } else if (!setup_complete && (provisioned || have_wifi)) {
        ESP_LOGW(TAG, "partial setup at boot (wifi=%d token=%d); clearing for clean pair", have_wifi, provisioned);
        if (!config_clear_setup()) ESP_LOGE(TAG, "partial setup deletion could not be verified");
    }
    if (!(setup_complete && config_is_provisioned())) {
        config_erase_key("api_url");
        config_erase_key("api_url_v2");
        config_erase_key("noise_host");
        vm_api_set_base_url(NULL);
        noise_ctrl_set_host(NULL);
    }
    printf("[p5] boot: setup_complete=%d provisioned=%d saved_wifi=%d\r\n", setup_complete, config_is_provisioned(),
           have_wifi);
    s_setup_stage = setup_complete ? "done" : "idle";
    if (!setup_complete) {
        start_ble_setup(); // unpaired devices advertise automatically (upstream)
    }

    // Supervisor: (re)start Wi-Fi + VM connect while paired and the control session is not running.
    uint32_t backoff_ms = 0;
    for (;;) {
        if (config_setup_complete() && config_is_provisioned() && !noise_ctrl_is_running()
            && !atomic_load(&s_cloud_conn_busy)) {
            if (backoff_ms) vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            if (config_setup_complete() && !noise_ctrl_is_running()) {
                start_cloud_conn();
                backoff_ms = backoff_ms ? (backoff_ms * 2 > 60000 ? 60000 : backoff_ms * 2) : 5000;
            }
        } else if (noise_ctrl_is_connected()) {
            backoff_ms = 0;
        }
#if CONFIG_HOMEHUB_TUNNEL
        tunnel_reconcile();
#endif
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void hl_link_boot_start(void) {
    if (xTaskCreate(link_boot_task, "link_boot", 4096 / sizeof(StackType_t), NULL, 4, NULL) != pdPASS) {
        printf("[p5] link_boot task create failed\r\n");
    }
}

// ---- Public entry (shell) ----------------------------------------------------

const ble_callbacks_t *hl_link_app_callbacks(void) { return &s_cbs; }

void hl_link_app_init(void) {
    if (s_inited) return;
    s_setup_window_lock = xSemaphoreCreateMutex();
#if CONFIG_HOMEHUB_TUNNEL
    /* p7.4a: a binary semaphore, as upstream (app.c 2568). The device.set_vm / reset_vm / unpair commands take the gate
     * on the control-session task and release it on the ws_control worker; a FreeRTOS mutex may only be given by the
     * task that holds it (xTaskPriorityDisinherit asserts pxTCB == pxCurrentTCB: p7.4 crashed there on reset_vm).
     * The A2 build has no such hand-over and keeps the p6.3 mutex unchanged. */
    s_operation_gate = xSemaphoreCreateBinary();
    if (s_operation_gate) xSemaphoreGive(s_operation_gate);
#else
    s_operation_gate = xSemaphoreCreateMutex();
#endif
    s_auth_lock = xSemaphoreCreateMutex();
    identity_init();
    config_store_init();
    wifi_known_init();
    link_pairing_init(identity_node_id(), identity_device_id(), identity_mac(), HL_FW_VERSION,
                      identity_sdk_token());
    vm_api_set_sdk_token(identity_sdk_token());
    {
        char api[256];
        vm_api_set_base_url(config_get_str("api_url_v2", api, sizeof(api)) ? api : NULL);
        char nh[160];
        noise_ctrl_set_host(config_get_str("noise_host", nh, sizeof(nh)) ? nh : NULL);
    }
    noise_ctrl_init(identity_node_id(), identity_ble_name(), on_ws_control_status);
#if CONFIG_HOMEHUB_TUNNEL
    {
        cJSON_Hooks hooks = { hl_cjson_malloc, free };
        cJSON_InitHooks(&hooks);
    }
    net_discovery_init();
    noise_ctrl_set_command_cb(on_control_command);
#endif
    // Only the hint gadgets.muse.ai displays; the full token is never logged.
    ESP_LOGI(TAG, "  SDK token:  %.12s", identity_sdk_token() ? identity_sdk_token() : "(none)");
    s_inited = true;
    if (!button_init(on_btn_short, on_btn_double, on_btn_long)) {
        ESP_LOGW(TAG, "button init failed - physical setup reset unavailable");
    }
}

static int hl_pair_cmd(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "confirm")) {
        on_button_short_press("hl_pair confirm (test)");
    } else if (argc >= 2 && !strcmp(argv[1], "status")) {
        printf("[p5] stage=%s confirm_required=%d confirmed=%d provisioning=%d gen=%lu connected=%d heap=%u\r\n",
               s_setup_stage, link_pairing_confirmation_required(), link_pairing_session_confirmed(),
               link_pairing_provisioning_session_valid(0), (unsigned long)link_pairing_session_generation(),
               ble_server_has_connection(), (unsigned)kfree_size(0));
    } else {
        printf("usage: hl_pair confirm | status   (confirm = TEST-ONLY stand-in for SW1)\r\n");
    }
    return 0;
}

static esp_err_t cloud_count_cb(esp_http_client_event_t *e) {
    if (e->event_id == HTTP_EVENT_ON_DATA) *(size_t *)e->user_data += (size_t)e->data_len;
    return ESP_OK;
}

/* hl_cloud: P5.2 bench commands (no secrets are ever printed).
 *   hl_cloud status   stored pairing (presence/lengths only), setup_complete, heap
 *   hl_cloud vms      fetch_vms with the stored device token (TLS to api_url_v2 / api.muse.ai)
 *   hl_cloud https <url>   plain GET through the same HTTP/TLS stack; prints status + byte count
 *   hl_cloud connect  fetch_vms + start the Noise control session (what a paired board does after Wi-Fi is up)
 *   hl_cloud disconnect   stop the Noise control session
 *   hl_cloud unpair   clear local pairing + setup_complete (the Muse-side record stays) */
static void cloud_task(void *arg) {
    char *a = arg;
    if (!strcmp(a, "vms")) {
        if (operation_gate_take(pdMS_TO_TICKS(5000), "hl_cloud vms")) {
            heap_note("before TLS");
            uint32_t t0 = xTaskGetTickCount();
            vm_info_t vms[VM_API_MAX_VMS];
            memset(vms, 0, sizeof(vms));
            int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
            printf("[p5] fetch_vms -> %d\r\n", count);
            if (count > 0) log_vms(vms, count);
            bool ok = count > 0;
            vm_list_free(vms, count > 0 ? count : 0);
            printf("[p5] hl_cloud vms: %s in %lu ms\r\n", ok ? "OK" : "FAILED",
                   (unsigned long)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
            heap_note("after TLS");
            operation_gate_give();
        }
    } else if (!strncmp(a, "https ", 6)) {
        size_t total = 0;
        esp_http_client_config_t cfg = { .url = a + 6, .method = HTTP_METHOD_GET, .timeout_ms = 15000,
                                         .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
                                         .event_handler = cloud_count_cb, .user_data = &total };
        heap_note("before TLS");
        uint32_t t0 = xTaskGetTickCount();
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        esp_err_t err = c ? esp_http_client_perform(c) : ESP_FAIL;
        int st = c ? esp_http_client_get_status_code(c) : 0;
        esp_http_client_cleanup(c);
        printf("[p5] hl_cloud https: err=%d status=%d body=%u bytes in %lu ms\r\n", (int)err, st, (unsigned)total,
               (unsigned long)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
        heap_note("after TLS");
    } else if (!strcmp(a, "connect")) {
        /* Same path as a paired board after boot: fetch_vms with the stored device token, then Noise. */
        if (operation_gate_take(pdMS_TO_TICKS(5000), "hl_cloud connect")) {
            /* network_ssid is register metadata only; known after a BLE provision, else omitted. */
            heap_note("before connect");
            bool ok = connect_preferred_vm_with_gate_held(0);
            printf("[p5] hl_cloud connect: %s\r\n", ok ? "control session starting" : "FAILED");
            operation_gate_give();
        }
    } else if (!strcmp(a, "disconnect")) {
        noise_ctrl_disconnect();
        printf("[p5] hl_cloud disconnect: done; running=%d\r\n", noise_ctrl_is_running());
        heap_note("after disconnect");
    } else if (!strcmp(a, "unpair")) {
        on_unpair(); /* test-only path = the BLE "unpair" action (local reset, no restart) */
#if defined(HL_VMTEST) && CONFIG_HOMEHUB_TUNNEL
    } else if (!strncmp(a, "vmcmd ", 6)) {
        /* P7.4 TEST ONLY (make HL_VMTEST=1): feed one management command to the same callback the control session
         * calls (on_control_command), as if the server had sent it. The server never advertises these commands to
         * Muse (upstream keeps them out of link.register), so a chat request cannot reach them. */
        const char *sub = a + 6;
        const char *command = !strcmp(sub, "list") ? "device.list_vms" : !strcmp(sub, "reset") ? "device.reset_vm" :
                              !strcmp(sub, "unpair") ? "device.unpair" : !strncmp(sub, "set", 3) ? "device.set_vm" : NULL;
        if (!command) {
            printf("[vmtest] usage: hl_cloud vmcmd list | reset | set <vm_url> | unpair\r\n");
        } else {
            cJSON *params = cJSON_CreateObject();
            if (!strncmp(sub, "set ", 4) && sub[4]) cJSON_AddStringToObject(params, "url", sub + 4);
            uint32_t t0 = xTaskGetTickCount();
            printf("[vmtest] >>> %s\r\n", command);
            cJSON *result = on_control_command(command, params, "vmtest", 0);
            char *text = result ? cJSON_PrintUnformatted(result) : NULL;
            printf("[vmtest] <<< %s -> %s (%lu ms)\r\n", command, text ? text : "(no result)",
                   (unsigned long)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
            if (text) cJSON_free(text);
            cJSON_Delete(result);
            cJSON_Delete(params);
        }
#endif
    }
    printf("[p5] cloud task stack free %u B\r\n", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    free(a);
    vTaskDelete(NULL);
}

static int hl_cloud_cmd(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "status")) {
        printf("[fw] version=%s built=%s %s\r\n", HL_FW_VERSION, __DATE__, __TIME__);
        char *acc = load_token("access_token"), *ref = load_token("refresh_token");
        char api[256] = "", nh[160] = "";
        bool have_api = config_get_str("api_url_v2", api, sizeof(api));
        bool have_nh = config_get_str("noise_host", nh, sizeof(nh));
        printf("[p5] cloud: setup_complete=%d provisioned=%d access=%u refresh=%u api_url_v2=%s noise_host=%s "
               "tls_ready=%d noise_running=%d noise_connected=%d heap=%u ocram_largest=%u wram_largest=%u\r\n",
               config_setup_complete(),
               config_is_provisioned(), (unsigned)(acc ? strlen(acc) : 0), (unsigned)(ref ? strlen(ref) : 0),
               have_api ? api : "(default)", have_nh ? nh : "-", esp_crt_bundle_attach(NULL) == ESP_OK,
               noise_ctrl_is_running(), noise_ctrl_is_connected(), (unsigned)kfree_size(0),
               (unsigned)hl_heap_ocram_largest(), (unsigned)hl_heap_wram_largest());
        unsigned busy = 0, st_ok = 0, hp_ok = 0, refused = 0;
        hl_task_slot_stats(&busy, &st_ok, &hp_ok, &refused);
        printf("[p5] tasks: slot_busy=0x%x static_ok=%u heap_ok=%u refused=%u ocram_free=%u wram_free=%u\r\n", busy,
               st_ok, hp_ok, refused, (unsigned)kfree_size(MM_HEAP_OCRAM_0), (unsigned)kfree_size(MM_HEAP_WRAM_0));
#if CONFIG_HOMEHUB_TUNNEL
        tunnel_stats_t ts;
        tunnel_netif_get_stats(&ts);
        printf("[p7] tunnel: connected=%d link=%d rx_pkts=%lu rx_bytes=%lu tx_pkts=%lu tx_bytes=%lu tx_dropped=%lu "
               "psram_free=%u\r\n", noise_tunnel_is_connected(), atomic_load(&s_tun_link_up),
               (unsigned long)ts.rx_pkts, (unsigned long)ts.rx_bytes, (unsigned long)ts.tx_pkts,
               (unsigned long)ts.tx_bytes, (unsigned long)ts.tx_dropped, (unsigned)kfree_size(MM_HEAP_PSRAM_0));
#endif
        free(acc);
        free(ref);
        return 0;
    }
    if (argc >= 2 && (!strcmp(argv[1], "vms") || !strcmp(argv[1], "unpair") || !strcmp(argv[1], "connect") ||
#if defined(HL_VMTEST) && CONFIG_HOMEHUB_TUNNEL
                      (!strcmp(argv[1], "vmcmd") && argc >= 3) ||
#endif
                      !strcmp(argv[1], "disconnect") || (!strcmp(argv[1], "https") && argc >= 3))) {
        /* P5.4.4: hl_cloud runs on the shared static worker slot when it is free; otherwise it needs a heap block
         * (p6.2: OCRAM, or WRAM keeping the Wi-Fi reserve; a failed allocation resets the board), so refuse instead. */
        size_t ocram_largest = 0;
        if (!hl_task_can_start("hl_cloud", HL_CLOUD_TASK_STACK, &ocram_largest)) {
            printf("[p5] hl_cloud %s: refused, worker slot busy, OCRAM largest %u B / WRAM largest %u B (keeps %u B) "
                   "< %u B needed\r\n",
                   argv[1], (unsigned)ocram_largest, (unsigned)hl_heap_wram_largest(), (unsigned)HL_GUARD_WRAM_RESERVE,
                   (unsigned)hl_heap_required_for_stack(HL_CLOUD_TASK_STACK));
            return 0;
        }
        char buf[300];
#if defined(HL_VMTEST) && CONFIG_HOMEHUB_TUNNEL
        snprintf(buf, sizeof buf, "%s%s%s%s%s", argv[1], argc >= 3 ? " " : "", argc >= 3 ? argv[2] : "",
                 argc >= 4 ? " " : "", argc >= 4 ? argv[3] : "");
#else
        snprintf(buf, sizeof buf, "%s%s%s", argv[1], argc >= 3 ? " " : "", argc >= 3 ? argv[2] : "");
#endif
        char *a = strdup(buf);
        if (!a || hl_task_create_guarded(cloud_task, "hl_cloud", HL_CLOUD_TASK_STACK, a, 5, NULL) != pdPASS) {
            free(a);
            printf("[p5] hl_cloud: cannot start task\r\n");
        }
        return 0;
    }
    printf("usage: hl_cloud status | vms | connect | disconnect | https <url> | unpair\r\n");
    return 0;
}
SHELL_CMD_EXPORT_ALIAS(hl_cloud_cmd, hl_cloud, hl_cloud status|vms|connect|disconnect|https url|unpair);
SHELL_CMD_EXPORT_ALIAS(hl_pair_cmd, hl_pair, hl_pair confirm|status);
