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
#include "link_events.h" /* SYNC 14aa2e13 */
#include "muse_server_hosts.h" /* SYNC 14aa2e13: endpoints_from_store() */
#include "token_fp.h" /* SYNC 14aa2e13: SDK token fingerprint for the boot log */
#include "esp_random.h" /* SYNC 093f5309: jittered_us() */
#include "owner_data.h"  /* SYNC 093f5309: owner-data wipe hooks (port/hl_owner_data.c stand-ins) */
#include "setup_boot.h"  /* SYNC 093f5309: upstream's pure boot decision, verbatim */
#include "esp_system.h"  /* SYNC 093f5309: hl_run_shutdown_handlers() before a planned restart */
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
#include "bug_report.h"     /* SYNC 14aa2e13 stage 2: bug.report */
#include "diagnostic_log.h"
#endif
#include "hl_ui.h"
#include "bl_sys.h"

#ifndef HL_FW_VERSION
#define HL_FW_VERSION "homelink616-p6.3"
#endif

static const char *TAG = "link.app";

/* ---- Upstream sync 14aa2e13, stage 2 (details in SYNC_NOTES.md section 13) -----------------------------------
 * Ported in stage 2 (none of it run on a board): #266 unpair scopes (setup_reset_scope_t), boot rules, deferred
 * unpair after a revoked token, 403 refusal backoff, once-a-minute retry of a missing VM session; #474
 * link_keep_wifi(); #469 cached-AP quick join; link_events WIFI_UP/DOWN (polled).
 * Still open:
 * SYNC-TODO(proactive refresh): see ensure_access_token_ready_with_gate_held().
 * SYNC-TODO(#470 app part): pairing timeouts still run as tasks, not esp_timer one-shots (allowed by the evaluation).
 * bug.report: dispatched in on_control_command() (PSRAM build; CONFIG_HOMEHUB_SUPPORT_BUG_REPORT in sdkconfig.h).
 * SYNC-TODO(net.forward): command not dispatched here (CONFIG_HOMEHUB_NET_FORWARD=0).
 * SYNC-TODO(join ranking): join_saved_wifi() still tries saved networks in saved order; upstream's channel hint
 *   persistence, channel probe, scan ranking and hidden-network probe (join_saved_networks) are not ported. */

/* ---- Upstream sync 093f5309 (details in SYNC_NOTES3.md section 3). Line numbers below marked "@093" are
 * esp32/main/app.c at 093f5309 (sync_tools/ref/app.093f5309.c). None of it has run on a board.
 * Ported: reset scopes (every unpair/reset forgets Wi-Fi; a failed setup keeps its network), owner-reset resume at
 * boot, boot decision through upstream setup_boot.h, "set up with no node id" unpair at boot, withheld credentials,
 * staged setup + commit marks, auth_ok after the commit, wifi_failed reasons, Wi-Fi kind (auth) of a setup,
 * preferred_vm_id (setup_vm), VM wake, noise_ctrl_forget() on every setup change, restart after every unpair.
 * Still open (each also has a SYNC-TODO at its place):
 * SYNC-TODO(wifi trial): upstream's Wi-Fi trial (wifi_known_trial_*, wifi_trial_tick, 2-minute setup trial, #657)
 *   and the put-back of the networks saved before a failed setup (wifi_known_snapshot/put_back) are not ported.
 * SYNC-TODO(revoked check): upstream re-reads the stored refresh token before a revoked token's unpair
 *   (refused_refresh_checked_locked, s_revoked_setup_gen); here the unpair runs without that check.
 *   (run_deferred_resets()' growing wait is ported, counted in 1 s supervisor ticks instead of 5 s heartbeats.)
 * SYNC-TODO(list_vms task): device.list_vms still answers on the session task (upstream: its own task + budget).
 * SYNC-TODO(token retry spread): app.c's jittered retry floors (#599) are only applied to VM wakes here. */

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
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
/* SYNC 14aa2e13: upstream app.c 2748-2779 bug_report_command(), unchanged. The report itself is built by
 * muse/bug_report.c on its own task and comes back as this invoke's result (noise_ctrl_send_command_result). */
static cJSON *bug_report_command(const char *request_id, noise_ctrl_session_generation_t session_generation) {
    cJSON *async = cJSON_CreateObject();
    if (!async || !cJSON_AddBoolToObject(async, "_async", true)) {
        cJSON_Delete(async);
        return command_error("out_of_memory", "failed to start bug report");
    }

    bug_report_start_status_t status = bug_report_start(request_id, session_generation);
    if (status == BUG_REPORT_START_ACCEPTED) return async;
    cJSON_Delete(async);

    switch (status) {
        case BUG_REPORT_START_INVALID_REQUEST_ID:
            return command_error("invalid_params", "request_id is invalid");
        case BUG_REPORT_START_INVALID_SESSION:
            return command_error("unavailable", "control session is unavailable");
        case BUG_REPORT_START_BUSY:
            return command_error("busy", "another bug report is active");
        case BUG_REPORT_START_TASK_UNAVAILABLE:
            return command_error("unavailable", "bug report worker is unavailable");
        case BUG_REPORT_START_OUT_OF_MEMORY:
            return command_error("out_of_memory", "failed to start bug report");
        case BUG_REPORT_START_ACCEPTED:
        default:
            return command_error("internal", "failed to start bug report");
    }
}
#endif

static cJSON *on_control_command(const char *command, cJSON *params, const char *request_id,
                                 noise_ctrl_session_generation_t session_generation) {
    cJSON *vm_result = hl_vm_command(command, params);
    if (vm_result) return vm_result;
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
    if (strcmp(command, "bug.report") == 0) { /* app.c 3030-3033 */
        return bug_report_command(request_id, session_generation);
    }
#endif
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

static bool open_setup_window(const char *reason);

/* Upstream on_button_short_press (app.c 2199); factory test is not ported. */
/* SYNC 14aa2e13 (#453): pressed_after_us = a time the control was last seen up before the press began; only a press
 * that began after the prompt was armed confirms. SW1 passes button_pressed_after_us(); the TEST-ONLY shell command
 * `hl_pair confirm` passes the current time (it is typed after the prompt appears). */
static void on_button_short_press(const char *source, int64_t pressed_after_us) {
    if (link_pairing_confirmation_required()) {
        if (!ble_server_has_connection()) {
            ESP_LOGI(TAG, "%s ignored; no active BLE session", source);
            return;
        }
        if (config_setup_state() == CONFIG_SETUP_UNKNOWN) { // no setup confirmed over what may be an owner's
            ESP_LOGI(TAG, "%s didn't confirm: the setup marker can't be read", source);
            return;
        }
        uint32_t session_generation = link_pairing_confirm_active_session(pressed_after_us);
        if (session_generation) {
            notify_pairing_confirmed(session_generation);
            ESP_LOGI(TAG, "%s confirmed active pairing session", source);
        } else {
            ESP_LOGI(TAG, "%s ignored; confirmation not armed yet", source);
        }
        return;
    }
    if (config_setup_unset()) {
        (void)open_setup_window(source);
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
    cJSON_AddStringToObject(root, "node_id", identity_setup_node_id()); /* SYNC 14aa2e13 (#414), as upstream */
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
        cJSON_AddBoolToObject(e, "secure", wifi_mgr_authmode_asks_password(scan[i].auth_mode));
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

static void auth_lock_take(void) { if (s_auth_lock) xSemaphoreTake(s_auth_lock, portMAX_DELAY); }
static void auth_lock_give(void) { if (s_auth_lock) xSemaphoreGive(s_auth_lock); }

static bool operation_gate_take(TickType_t wait_ticks, const char *operation) {
    if (s_operation_gate && xSemaphoreTake(s_operation_gate, wait_ticks) == pdTRUE) return true;
    ESP_LOGW(TAG, "%s blocked; another setup operation is active", operation);
    return false;
}
static void operation_gate_give(void) { if (s_operation_gate) xSemaphoreGive(s_operation_gate); }

/* ---- SYNC 14aa2e13 (#266): credential-refusal backoff and deferred unpair, as upstream app.c ------------------
 * Line numbers are esp32/main/app.c @14aa2e13. All of these are read/written under s_auth_lock except the atomic. */
#define VM_AUTH_REFRESH_RETRY_INTERVAL_US (60LL * 1000000LL)      /* app.c 157 */
#define VM_AUTH_REFRESH_MAX_INTERVAL_US   (30LL * 60LL * 1000000LL) /* app.c 158 */
static int64_t s_last_vm_auth_refresh_attempt_us = 0;             /* app.c 189 */
/* When device credentials were last refused. The refusal backoff runs from this, not from the scheduler's stamp
 * (app.c 190-194). */
static int64_t s_last_vm_auth_refusal_us = 0;
/* When the supervisor last retried a paired device's missing VM session (app.c 198). */
static int64_t s_last_link_session_retry_us = 0;
static int64_t s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US; /* app.c 203 */
static uint8_t s_vm_auth_refusals = 0;                            /* app.c 204 */
static bool s_vm_auth_refresh_pending = false;                    /* app.c 205 */
/* Deferred to the supervisor task (upstream: the app task): an unpair keeps Wi-Fi (app.c 208). */
static atomic_bool s_unpair_pending = ATOMIC_VAR_INIT(false);
/* SYNC 093f5309, as upstream app.c: a revoked token's unpair (device key kept), a boot's unpair that could not
 * finish, the pairing counter (a setup committed, or an unpair), and "this setup's credentials are staged, not yet
 * the pairing's" (app.c @093 s_setup_credentials_on_trial). */
static atomic_bool s_token_revoked_reset_pending = ATOMIC_VAR_INIT(false);
static atomic_bool s_boot_unpair_pending = ATOMIC_VAR_INIT(false);
static atomic_uint s_setup_gen = ATOMIC_VAR_INIT(0);
static atomic_bool s_setup_credentials_on_trial = ATOMIC_VAR_INIT(false);
/* The session whose Wi-Fi join failed and may try again (app.c @093 284): its retry renews the provisioning window. */
static uint32_t s_retry_session;

/* app.c @093 428 jittered_us(): a wait of us plus a random quarter of it. */
static int64_t jittered_us(int64_t us) { return us + (int64_t)(esp_random() % (uint32_t)(us / 4 + 1)); }

/* app.c 360 note_access_token_fresh(). Deliberately does NOT touch s_vm_auth_refusals (see upstream comment).
 * Upstream also restarts its proactive-refresh clock here; the proactive refresh is not ported (SYNC-TODO below). */
static void note_access_token_fresh(void) {
    s_last_vm_auth_refresh_attempt_us = 0;
}

/* app.c 391 count_vm_auth_refusal_unlocked(): one refusal widens the floor between refresh attempts:
 * 1m/2m/4m/8m/16m/30m. note_vm_credentials_accepted() drops it back to 1m. */
static void count_vm_auth_refusal_unlocked(void) {
    if (s_vm_auth_refusals < UINT8_MAX) s_vm_auth_refusals++;
    unsigned doublings = s_vm_auth_refusals - 1u;
    if (doublings > 5u) doublings = 5u;
    int64_t interval = VM_AUTH_REFRESH_RETRY_INTERVAL_US << doublings;
    if (interval > VM_AUTH_REFRESH_MAX_INTERVAL_US) {
        interval = VM_AUTH_REFRESH_MAX_INTERVAL_US;
    }
    s_vm_auth_refresh_interval_us = interval;
    s_last_vm_auth_refresh_attempt_us = esp_timer_get_time();
    s_last_vm_auth_refusal_us = s_last_vm_auth_refresh_attempt_us;
    ESP_LOGW(TAG, "VM credentials refused %u time(s) in a row; next refresh no sooner than %llds",
             (unsigned)s_vm_auth_refusals, (long long)(interval / 1000000));
}

/* app.c 408 */
static void note_vm_credentials_refused(void) {
    auth_lock_take();
    count_vm_auth_refusal_unlocked();
    auth_lock_give();
}

/* app.c 414 */
static bool vm_auth_backoff_active_unlocked(void) {
    return s_vm_auth_refusals > 0 && s_last_vm_auth_refusal_us
           && (esp_timer_get_time() - s_last_vm_auth_refusal_us) < s_vm_auth_refresh_interval_us;
}

/* app.c 420 */
static void note_vm_credentials_accepted(void) {
    auth_lock_take();
    bool was_backing_off = s_vm_auth_refusals > 0;
    s_vm_auth_refusals = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    auth_lock_give();
    if (was_backing_off) {
        ESP_LOGI(TAG, "VM credentials accepted; refresh backoff reset");
    }
}

static char *load_token_unlocked(const char *key) {
    if (config_credentials_withheld()) return NULL;   // a pair boot left unused (config_store.h) - SYNC 093f5309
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
    if (ok) note_access_token_fresh(); /* SYNC 14aa2e13: app.c 1250 */
    return ok;
}

static void store_pairing_username_unlocked(const char *username) {
    if (username && *username) config_set_str("username", username);
    else config_erase_key("username");
}

/* app.c @093 2085 setups_own_credentials() */
static bool setups_own_credentials(void) { return atomic_load(&s_setup_credentials_on_trial); }

/* SYNC 093f5309, app.c @093 2089 handle_device_token_revoked_unlocked(): a mint/refresh answered 401
 * (VM_API_ERR_REVOKED) - the credential was revoked, replaced by a newer pairing or already used and will never
 * work again. As upstream now: an unreadable setup marker holds everything for the next boot; a staged setup's
 * refusal clears only what it staged; otherwise the pairing goes WITH the saved Wi-Fi (config_unpair_until_restart:
 * config writes are held until the restart) and the device key stays. The caller hands the rest to the supervisor
 * (defer_unpair_after_revocation()). */
static void handle_device_token_revoked_unlocked(const char *context) {
    bool in_setup = setups_own_credentials();
    ESP_LOGW(TAG, "%s: device credentials revoked; unpairing", context);
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_vm_auth_refusals = 0;
    config_setup_t setup = config_setup_state();
    if (setup == CONFIG_SETUP_UNKNOWN) {
        ESP_LOGW(TAG, "%s: the setup marker can't be read; held for the next boot", context);
        config_hold_setup();
        return;
    }
    if (setup == CONFIG_SETUP_UNSET && config_setup_staged_or_unreadable()) {
        if (!config_clear_pairing()) ESP_LOGE(TAG, "%s: the staged setup's deletion could not be verified", context);
        return;
    }
    if (!owner_data_forget(context, !in_setup)) {
        ESP_LOGE(TAG, "%s: the owner data wipe wasn't recorded; the pairing stays for now", context);
    } else if (in_setup ? !(config_clear_pairing() && config_clear_setup_complete()) : !config_unpair_until_restart()) {
        ESP_LOGE(TAG, "%s: pairing credential deletion could not be verified", context);
    }
}

/* SYNC 14aa2e13 (#266), app.c 1350: a 403 (VM_API_ERR_AUTH) does not prove the credential is dead, and erasing it
 * would turn a refusal that passes into a lost pairing. Keep it and back off. */
static void note_device_token_refused_unlocked(const char *context) {
    ESP_LOGW(TAG, "%s: device credentials refused; keeping them", context);
    count_vm_auth_refusal_unlocked();
}

/* app.c @093 2128 defer_unpair_after_revocation(). Called WITHOUT the auth lock. During a setup the setup's own
 * failure path cleans up; on a paired device the supervisor loop (link_boot_task) finishes the unpair
 * (SETUP_RESET_KEEP_DEVICE_KEY) and restarts; after the restart the device advertises for setup, with NO saved
 * Wi-Fi (SYNC 093f5309: every unpair forgets the networks).
 * SYNC-TODO(revoked check): upstream notes s_setup_gen here and, before erasing, checks that the refresh token
 * stored now is still the refused one (a newer pairing is kept). Not ported: on this port only a BLE setup writes a
 * pair, and it holds the operation gate the deferred unpair also takes. */
static void defer_unpair_after_revocation(void) {
    led_status_set_state(LED_STATE_ERROR);
    if (setups_own_credentials()) {
        ESP_LOGW(TAG, "token revoked during setup; setup failure will clean state");
        return;
    }
    ESP_LOGW(TAG, "token revoked - deferring unpair to app task");
    atomic_store_explicit(&s_token_revoked_reset_pending, true, memory_order_release);
}

/* SYNC 093f5309, app.c @093 2145 paired_node_id(): the id the stored tokens are for, read again when it couldn't be
 * (identity_paired_node_id()), and the one link.register names. "": none to use (one stored but unreadable, or
 * credentials stored with none - firmware before ids were stored): nothing mints, refreshes or registers. */
static const char *paired_node_id(void) {
    const char *node_id = identity_paired_node_id();
    noise_ctrl_set_node_id(node_id);
    return node_id;
}

/* SYNC 14aa2e13 (#414): node_id = the id the tokens are for: identity_node_id() except in setup, which mints for
 * the id it offered (identity_setup_node_id()). (#221): remember the SDK token the pair was issued for.
 * (#266) app.c 1368: *revoked is set when the mint was answered 401. */
static bool mint_and_store_device_tokens_unlocked(const char *source_token, const char *username,
                                                  const char *node_id, bool *revoked) {
    if (!node_id || !node_id[0]) { /* SYNC 093f5309, as upstream */
        ESP_LOGE(TAG, "no node id for these credentials; nothing minted");
        return false;
    }
    vm_device_tokens_t tokens = {0};
    int rc = vm_api_mint_device_token(source_token, node_id, &tokens);
    if (rc == 0) {
        bool ok = store_token_pair_unlocked(tokens.access_token, tokens.refresh_token);
        if (ok) identity_note_paired_sdk_token();
        if (ok && username) store_pairing_username_unlocked(username);
        vm_device_tokens_free(&tokens);
        return ok;
    }
    vm_device_tokens_free(&tokens);
    if (rc == VM_API_ERR_REVOKED) {
        handle_device_token_revoked_unlocked("device token mint");
        if (revoked) *revoked = true;
    } else if (rc == VM_API_ERR_AUTH) {
        note_device_token_refused_unlocked("device token mint");
    } else {
        ESP_LOGW(TAG, "device token mint failed");
    }
    return false;
}

static bool accept_pairing_credentials(const char *access_token, const char *refresh_token, const char *username) {
    if (!access_token || !*access_token) return false;
    auth_lock_take();
    bool ok = false;
    /* SYNC 14aa2e13 (#414), as upstream: the node id device_info offered, which the app's tokens are for, is stored
     * first, so no tokens from this setup are ever kept without it (a failed setup clears both). */
    if (!config_set_str("node_id", identity_setup_node_id())) {
        ESP_LOGW(TAG, "could not store the node id");
    } else if (refresh_token && *refresh_token) {
        ok = store_token_pair_unlocked(access_token, refresh_token);
        if (ok) {
            identity_note_paired_sdk_token();
            store_pairing_username_unlocked(username);
        }
    } else if (!wifi_mgr_is_connected()) {
        ESP_LOGW(TAG, "cannot mint device token before WiFi is connected");
    } else {
        ESP_LOGI(TAG, "no refresh_token supplied; minting device token pair");
        ok = mint_and_store_device_tokens_unlocked(access_token, username, identity_setup_node_id(), NULL);
    }
    auth_lock_give();
    if (ok && identity_refresh_node_id()) {
        ESP_LOGI(TAG, "node id is now %s", identity_node_id());
        noise_ctrl_set_node_id(identity_node_id());
    }
    return ok;
}

/* Upstream ensure_access_token_ready_with_gate_held() (app.c 1476-1589) minus the legacy auth_token migration
 * (Home Link never shipped firmware with that key) and the proactive timer. Kept: mint when only an access token
 * exists, refresh on rejection via the refresh-token leg only.
 * SYNC 14aa2e13 (#221): the once-per-boot "refresh to report the SDK token" is gone upstream and here.
 * SYNC 14aa2e13 (#266): the refusal backoff gates the mint (app.c 1496) and the forced refresh (app.c 1514); a 401
 * sets `revoked`, and the unpair is deferred after the auth lock is released (app.c 1585).
 * The expires_in/Date bookkeeping (store_refreshed_pair_unlocked/access_expires_from) is a no-op upstream without
 * CONFIG_MUSE_GADGET_BLE_AUDIO (app.c 1316-1319: it just calls store_token_pair_unlocked), so nothing to port.
 * SYNC-TODO(proactive refresh): upstream's CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS refresh (default 30 days of
 * uptime, driven by a "device token maintenance" call on every heartbeat, app.c 4706-4710) is NOT ported: it would
 * open a refresh TLS connection next to a live Noise session, which this board could not do before PSRAM
 * (P5.4.3, "Failed to allocate 16717 bytes"); whether the PSRAM build has room must be measured on a board. */
static bool ensure_access_token_ready_with_gate_held(bool access_token_rejected, bool allow_stale_on_refresh_failure) {
    auth_lock_take();
    bool ok = false;
    bool revoked = false;
    char *access = load_token_unlocked("access_token");
    char *refresh = NULL;
    if (!access) goto done;
    refresh = load_token_unlocked("refresh_token");
    if (!refresh) {
        /* A mint refused with a 403 keeps its source token: wait out the refusal backoff before minting again. */
        if (vm_auth_backoff_active_unlocked()) goto done;
        ESP_LOGI(TAG, "access_token has no refresh_token; minting device pair");
        ok = mint_and_store_device_tokens_unlocked(access, NULL, paired_node_id(), &revoked);
        goto done;
    }
    if (!access_token_rejected) {
        ok = true;
        goto done;
    }
    if (vm_auth_backoff_active_unlocked()) {
        /* Credentials were refused moments ago. Asking again on every reconnect only hammers the refresh
         * endpoint; wait out the refusal backoff (app.c 1514). */
        goto done;
    }
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    /* SYNC 093f5309 (66497341 "use stored node IDs consistently"), app.c @093: the refresh names the stored id; with
     * none to use nothing is asked. */
    const char *refresh_node = paired_node_id();
    if (!refresh_node[0]) {
        ESP_LOGE(TAG, "no node id for these credentials; nothing refreshed");
        ok = allow_stale_on_refresh_failure;
        goto done;
    }
    int rc = vm_api_refresh_device_token(NULL, refresh, refresh_node, &tokens, &method);
    if (rc == 0) {
        ok = store_token_pair_unlocked(tokens.access_token, tokens.refresh_token);
        vm_device_tokens_free(&tokens);
        ESP_LOGI(TAG, "device token refresh stored (method=%d)", (int)method);
        goto done;
    }
    vm_device_tokens_free(&tokens);
    /* SYNC 14aa2e13 (#266), as upstream: only a 401 (REVOKED) unpairs; a 403 (AUTH) keeps the credentials. */
    if (rc == VM_API_ERR_AUTH || rc == VM_API_ERR_REVOKED) {
        if (allow_stale_on_refresh_failure) {
            ESP_LOGW(TAG, "device token refresh rejected; keeping stale token");
            ok = true;
            goto done;
        }
        if (rc == VM_API_ERR_REVOKED) {
            handle_device_token_revoked_unlocked("device token refresh");
            revoked = true;
        } else {
            note_device_token_refused_unlocked("device token refresh");
        }
        ok = false;
        goto done;
    }
    ESP_LOGW(TAG, "device token refresh failed");
    ok = allow_stale_on_refresh_failure;
done:
    free(access);
    free(refresh);
    auth_lock_give();
    if (revoked) {
        defer_unpair_after_revocation();
    }
    return ok;
}

static int fetch_vms_with_refresh_with_gate_held(vm_info_t *vms, int max) {
    if (!ensure_access_token_ready_with_gate_held(false, true)) return VM_API_ERR_FAILED;
    char *access = load_token("access_token");
    if (!access) return VM_API_ERR_FAILED;
    int count = vm_api_fetch_vms(access, vms, max);
    free(access);
    if (count >= 0) note_vm_credentials_accepted(); /* SYNC 14aa2e13: app.c 1603 */
    if (count != VM_API_ERR_AUTH) return count;
    ESP_LOGW(TAG, "VM fetch rejected token; forcing refresh");
    if (!ensure_access_token_ready_with_gate_held(true, false)) return VM_API_ERR_AUTH;
    access = load_token("access_token");
    if (!access) return VM_API_ERR_FAILED;
    count = vm_api_fetch_vms(access, vms, max);
    free(access);
    if (count == VM_API_ERR_AUTH) {
        /* Deliberately NOT a revocation (upstream app.c 1617-1636): the credential we were just handed does not
         * work; only a refresh refused with a 401 proves the pairing is gone. Re-arm and widen the refresh floor
         * that storing the (dead) pair just cleared. */
        ESP_LOGW(TAG, "VM fetch still rejected after refresh; leaving pairing intact and retrying later");
        note_vm_credentials_refused();
    } else if (count >= 0) {
        note_vm_credentials_accepted();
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

/* SYNC 093f5309 (d2d33aff/78178573), app.c @093 vm_wake_hash()/vm_wake_target(): the VM the session connects to;
 * a VM wake's limits and holds are that VM's (on_vm_unreachable(), further down). */
static atomic_uint s_vm_wake_vm = ATOMIC_VAR_INIT(0);
static unsigned vm_wake_hash(const char *vm_id) { /* FNV-1a; 0 is "none yet" */
    unsigned h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)vm_id; p && *p; p++) h = (h ^ *p) * 16777619u;
    return h ? h : 1u;
}
static void vm_wake_target(const char *vm_id) { atomic_store(&s_vm_wake_vm, vm_wake_hash(vm_id)); }

static bool connect_vm_target(const vm_info_t *target) {
    // vm_connect_params() owns the whole admission decision (upstream vm_connect.h).
    char vm_id[128];
    const char *auth_token = NULL;
    if (!vm_connect_params(target, vm_id, sizeof(vm_id), &auth_token)) {
        ESP_LOGE(TAG, "no usable vm_id/token for VM entry");
        return false;
    }
    /* SYNC 093f5309, as upstream: never register under a guessed id. (Upstream also refuses a VM other than the one
     * a device key binds to; CONFIG_HOMEHUB_DEVICE_KEY_AUTH is off here, so there is never a binding.) */
    if (!paired_node_id()[0]) {
        ESP_LOGE(TAG, "no node id for these credentials; not registering");
        return false;
    }
    const char *network_ssid = s_wifi_ssid_now[0] ? s_wifi_ssid_now : NULL;
    bool ctrl_started = noise_ctrl_connect(vm_id, auth_token, network_ssid);
    if (!ctrl_started) {
        ESP_LOGE(TAG, "noise control start failed for %s", target->vm_url ? target->vm_url : "?");
        return false;
    }
    vm_wake_target(vm_id);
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
    /* SYNC 093f5309 (e89acb6c, #644), app.c @093 load_unbound_vm_choice() + vm_select_unbound() (vm_connect.h):
     * 1. the VM device.set_vm chose (vm_url); 2. the VM the phone was on during setup (setup_vm = provision_v2's
     * preferred_vm_id); 3. the account's default, else the first listed. */
    char picked_url[256] = {0}, setup_vm_id[DEVICE_KEY_VM_ID_MAX + 1] = {0};
    if (!config_get_str("vm_url", picked_url, sizeof(picked_url))) picked_url[0] = '\0';
    if (!config_get_str("setup_vm", setup_vm_id, sizeof(setup_vm_id))) setup_vm_id[0] = '\0';
    const vm_info_t *target = vm_select_unbound(vms, count, picked_url, setup_vm_id);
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

// VM credential refresh on ws_auth_failed / ws_refresh_needed, and (SYNC 14aa2e13, #266) the once-a-minute retry of
// a paired device's missing VM session. Upstream app.c 1697-1758 (finish_vm_auth_refresh_task, vm_auth_refresh_task,
// schedule_vm_auth_refresh): one task at a time; the floor between attempts is s_vm_auth_refresh_interval_us
// (1 minute, widened to 30 minutes by refusals), stamped under the auth lock.
// Port differences kept from before the sync (board-proven, P5.4.3): the task waits up to 30 s for the operation
// gate (upstream: skips if busy), and never runs the refresh TLS next to a Noise session (see below).
#define VM_REFRESH_FOR_AUTH    ((void *)0) /* ws_auth_failed / ws_refresh_needed: the running session needs new creds */
#define VM_REFRESH_FOR_MISSING ((void *)1) /* supervisor: paired, Wi-Fi up, no session running */

static void finish_vm_auth_refresh_task(void) {
    auth_lock_take();
    s_vm_auth_refresh_pending = false;
    auth_lock_give();
}

static void vm_auth_refresh_task(void *arg) {
    if (operation_gate_take(pdMS_TO_TICKS(30000), "VM credential refresh")) {
        /* P5.4.3: never run the refresh TLS next to a Noise session. Both need ~17 KB+ of heap at once and the
         * board has room for one: on 2026-11-02 the session came up while the refresh was mid-retry and the
         * refresh TLS failed with "Failed to allocate 16717 bytes". So:
         *  - session already connected (it recovered on the old credentials) -> nothing to refresh;
         *  - otherwise stop the Noise retry loop first, refresh, and on failure restart it on the old
         *    credentials so the device keeps retrying exactly as before. */
        if (noise_ctrl_is_connected()) {
            printf("[p5] VM credential refresh skipped: control session already connected\r\n");
        } else if (arg == VM_REFRESH_FOR_MISSING && noise_ctrl_is_running()) {
            /* The session was started (boot connect or another worker) while this retry waited for the gate. */
            printf("[p5] VM session retry skipped: control session already started\r\n");
        } else if (!(wifi_mgr_is_connected() && config_is_provisioned())) {
            ESP_LOGW(TAG, "cannot refresh VM credentials without WiFi and pairing"); /* app.c 1724 */
        } else {
            noise_ctrl_disconnect();
            bool ok = connect_preferred_vm_with_gate_held(0);
            ESP_LOGI(TAG, "VM credential refresh %s", ok ? "restarted the control session" : "failed");
            if (!ok && arg != VM_REFRESH_FOR_MISSING) {
                bool again = noise_ctrl_reconnect(s_wifi_ssid_now[0] ? s_wifi_ssid_now : NULL);
                printf("[p5] VM credential refresh failed: control session %s on old credentials\r\n",
                       again ? "restarted" : "NOT restarted (supervisor will retry)");
            }
        }
        operation_gate_give();
    }
    finish_vm_auth_refresh_task();
    vTaskDelete(NULL);
}

static void schedule_vm_auth_refresh_for(void *why) {
    int64_t now = esp_timer_get_time();
    auth_lock_take();
    if (s_vm_auth_refresh_pending) {
        auth_lock_give();
        return;
    }
    if (s_last_vm_auth_refresh_attempt_us
        && (now - s_last_vm_auth_refresh_attempt_us) < s_vm_auth_refresh_interval_us) {
        auth_lock_give();
        return;
    }
    s_vm_auth_refresh_pending = true;
    s_last_vm_auth_refresh_attempt_us = now;
    auth_lock_give();
    /* Guarded: created while the session is still up, when OCRAM is tightest. A refusal clears the pending flag
     * below; the next trigger past the floor schedules it again.
     * Stack: 8 KB for the auth refresh as before the sync; the session-missing retry does what the boot connect
     * does (token check + fetch_vms), so it gets the boot worker's 12 KB. */
    size_t stack = why == VM_REFRESH_FOR_MISSING ? 12288 : 8192;
    if (hl_task_create_guarded(vm_auth_refresh_task, "vm_auth_rfsh", stack, why, 4, NULL) != pdPASS) {
        finish_vm_auth_refresh_task();
        ESP_LOGE(TAG, "failed to start VM credential refresh task");
    }
}

static void schedule_vm_auth_refresh(void) { schedule_vm_auth_refresh_for(VM_REFRESH_FOR_AUTH); }

/* ---- VM wake: SYNC 093f5309 (d2d33aff "wake a VM the edge can't reach", 78178573 "/vm/wake trigger, 429/503/404
 * backoff"), upstream app.c @093 2694-2858, ported line for line except where noted. -----------------------------
 * A suspended VM has no route at the edge, so every connect to it fails until something wakes it. The Muse app
 * wakes it before connecting; a device that is the VM's only client has to ask itself (POST /vm/wake) when the
 * WebSocket upgrade answers 502/503/504 (noise_control.cpp calls on_vm_unreachable()). At most one wake per
 * VM_WAKE_INTERVAL_US, per VM_WAKE_REFUSED_INTERVAL_US once the API refused one or has no wake for it (404); a wake
 * the API limits (429, or 503 with a Retry-After) waits its Retry-After, a 429 without one twice the last such wait
 * up to VM_WAKE_LIMITED_MAX_US. Every wait runs up to a quarter longer at random (jittered_us()).
 * Port differences: the task is created through hl_task_create_guarded() (8 KB of internal RAM; a refusal just skips
 * this wake), and it runs its HTTPS request while the control session is in its reconnect backoff - the same two
 * TLS users at once that P5.4.3 found too much for a board WITHOUT PSRAM. NOT run on a board. */
#define VM_WAKE_INTERVAL_US         (30LL * 1000000LL)
#define VM_WAKE_REFUSED_INTERVAL_US (10LL * 60 * 1000000LL)
#define VM_WAKE_LIMITED_MAX_US      (60LL * 60 * 1000000LL)
#define VM_WAKE_BUDGET_MS 10000
#define VM_WAKE_VMS VM_API_MAX_VMS

typedef struct {
    bool used;
    unsigned vm;          // the VM (vm_wake_hash())
    int64_t due_us;       // no wake of this VM before
    int64_t backoff_us;   // its last limited wait without a Retry-After (0: none since an answer)
    bool refusal_logged, missing_logged;
} vm_wake_hold_t;

static atomic_bool s_vm_wake_pending = ATOMIC_VAR_INIT(false);
static int64_t s_vm_wake_due_us;   // no wake of any VM before (the floor)
static vm_wake_hold_t s_vm_wake_holds[VM_WAKE_VMS];
static unsigned s_vm_wake_for_setup;   // the pairing the floor and the holds are for

static int vm_wake_refused_with_gate_held(char **access, const char *vm_id, long *retry_after_s) {
    vm_info_t vms[VM_API_MAX_VMS];
    memset(vms, 0, sizeof(vms));
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count < 0) return VM_API_ERR_FAILED;   // no answer, or the token's own trouble: not the wake's
    vm_list_free(vms, count);
    char *now = load_token("access_token");
    if (!now) return VM_API_ERR_FAILED;
    if (strcmp(now, *access) == 0) {   // the token works: the wake itself was refused
        free(now);
        return VM_API_ERR_AUTH;
    }
    free(*access);
    *access = now;
    return vm_api_wake_vm(*access, vm_id, retry_after_s);
}

static vm_wake_hold_t *vm_wake_hold(unsigned vm, int64_t now) {
    vm_wake_hold_t *slot = NULL;
    for (int i = 0; i < VM_WAKE_VMS; i++) {
        vm_wake_hold_t *hold = &s_vm_wake_holds[i];
        if (hold->used && hold->vm == vm) return hold;
        if (slot && !slot->used) continue;
        if (!hold->used || (hold->due_us <= now && (!slot || (slot->backoff_us && !hold->backoff_us)))) slot = hold;
    }
    if (slot) *slot = (vm_wake_hold_t){.used = true, .vm = vm};
    return slot;
}

static int64_t vm_wake_limited_wait_us(vm_wake_hold_t *hold, long retry_after_s) {
    if (retry_after_s >= 0) {
        int64_t us = (int64_t)retry_after_s * 1000000LL;
        if (us < VM_WAKE_INTERVAL_US) return VM_WAKE_INTERVAL_US;
        return us > VM_WAKE_LIMITED_MAX_US ? VM_WAKE_LIMITED_MAX_US : us;
    }
    int64_t last = hold->backoff_us ? hold->backoff_us : VM_WAKE_INTERVAL_US;
    hold->backoff_us = last * 2 > VM_WAKE_LIMITED_MAX_US ? VM_WAKE_LIMITED_MAX_US : last * 2;
    return hold->backoff_us;
}

static void vm_wake_task(void *arg) {
    (void)arg;
    bool have_operation_gate = false;
    if (s_operation_gate) have_operation_gate = operation_gate_take(0, "VM wake");
    if (!s_operation_gate || have_operation_gate) {
        char vm_id[128];
        char *access = noise_ctrl_is_running() && noise_ctrl_copy_vm_id(vm_id, sizeof(vm_id))
                       ? load_token("access_token") : NULL;
        vm_wake_hold_t *hold = access && atomic_load(&s_setup_gen) == s_vm_wake_for_setup
                               ? vm_wake_hold(vm_wake_hash(vm_id), esp_timer_get_time()) : NULL;
        if (hold && esp_timer_get_time() < hold->due_us) hold = NULL;   // that VM is held off still
        if (hold) {
            ESP_LOGI(TAG, "VM %s unreachable; asking the API to wake it", vm_id);
            long retry_after_s = -1;
            int rc = vm_api_wake_vm(access, vm_id, &retry_after_s);
            if (rc == VM_API_ERR_AUTH && have_operation_gate) {
                vm_api_budget_begin(VM_WAKE_BUDGET_MS);
                rc = vm_wake_refused_with_gate_held(&access, vm_id, &retry_after_s);
                vm_api_budget_end();
            }
            // Another pairing's by now: its answer holds nothing off for it.
            if (atomic_load(&s_setup_gen) != s_vm_wake_for_setup) hold = NULL;
            if (hold) hold->due_us = 0;   // this answer decides the VM's next hold
            // None of these is a refused token (only fetch_vms says that): leave the pairing be.
            if (hold && rc == VM_API_ERR_LIMITED) {
                int64_t wait_us = vm_wake_limited_wait_us(hold, retry_after_s);
                hold->due_us = esp_timer_get_time() + jittered_us(wait_us);
                ESP_LOGW(TAG, "the API limited VM wakes; the next in %lld s or later", (long long)(wait_us / 1000000));
            } else if (hold && (rc == 0 || rc == VM_API_ERR_AUTH || rc == VM_API_ERR_NOT_FOUND)) {
                hold->backoff_us = 0;   // an answer that isn't a limit
            }
            if (hold && (rc == VM_API_ERR_AUTH || rc == VM_API_ERR_NOT_FOUND)) {
                hold->due_us = esp_timer_get_time() + jittered_us(VM_WAKE_REFUSED_INTERVAL_US);
                bool *logged = rc == VM_API_ERR_AUTH ? &hold->refusal_logged : &hold->missing_logged;
                if (!*logged) {
                    *logged = true;
                    ESP_LOGW(TAG, "the API %s; opening the Muse app wakes it",
                             rc == VM_API_ERR_AUTH ? "refused to wake the VM" : "has no wake for the VM (HTTP 404)");
                }
            }
        }
        free(access);
        if (have_operation_gate) operation_gate_give();
    }
    atomic_store(&s_vm_wake_pending, false);
    vTaskDelete(NULL);
}

// On the session task (noise_ctrl_set_vm_unreachable_cb()): never blocks.
static void on_vm_unreachable(void) {
    bool idle = false;
    if (!atomic_compare_exchange_strong(&s_vm_wake_pending, &idle, true)) return;
    unsigned setup = atomic_load(&s_setup_gen);
    if (setup != s_vm_wake_for_setup) {   // another pairing: none of this was its
        s_vm_wake_for_setup = setup;
        s_vm_wake_due_us = 0;
        memset(s_vm_wake_holds, 0, sizeof(s_vm_wake_holds));
    }
    int64_t now = esp_timer_get_time();
    vm_wake_hold_t *hold = now < s_vm_wake_due_us ? NULL : vm_wake_hold(atomic_load(&s_vm_wake_vm), now);
    if (!hold || now < hold->due_us) {
        atomic_store(&s_vm_wake_pending, false);
        return;
    }
    s_vm_wake_due_us = now + jittered_us(VM_WAKE_INTERVAL_US);
    if (hl_task_create_guarded(vm_wake_task, "vm_wake", 8192, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the VM wake task");
        atomic_store(&s_vm_wake_pending, false);
    }
}

/* SYNC 093f5309, app.c @093 1136 setup_reset_scope_t. Every unpair and reset now forgets the saved Wi-Fi with the
 * pairing (e0c94c3b); only a failed setup's own clean-up keeps the network that setup saved. A revoked refresh token
 * is an unauthenticated server signal and leaves the device key (never present on this build) in place. */
typedef enum {
    SETUP_RESET_UNPAIR,
    SETUP_RESET_KEEP_DEVICE_KEY,
    SETUP_RESET_FAILED_SETUP,
} setup_reset_scope_t;
static bool reset_setup_from_control(const char *source, setup_reset_scope_t scope);
static void restart_after_setup_reset(const char *source);

/* app.c @093 1150 queue_failed_reset(): a reset that failed without its record stored - writes stay held and the
 * whole of it is queued for the supervisor, never a restart that would lose it. */
static void queue_failed_reset(setup_reset_scope_t scope) {
    config_hold_writes_until_restart();
    if (scope == SETUP_RESET_UNPAIR) atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
}

/* app.c @093 1183 forget_owner_live(), reduced to what exists here: the connectivity history (RAM; the NVS copy is
 * never written on this port). No BLE bonds (hl_ble_bl.c keeps none), no crash report, no Muse settings. */
static bool forget_owner_live(void) { return link_events_forget_owner(); }

/* Upstream ws_unpaired_task (app.c @093 6488): wait 300 ms, then the same verified reset + restart as the other
 * unpairs. SYNC 093f5309: SETUP_RESET_UNPAIR (saved Wi-Fi goes too); not erased -> the supervisor tries again. */
static void ws_unpaired_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300));
    printf("[p6] server unpaired this device (node.unpaired)\r\n");
    if (!reset_setup_from_control("server unpair (node.unpaired)", SETUP_RESET_UNPAIR)) {
        atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
    }
    vTaskDelete(NULL); /* only reached if the reset did not go through */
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
            /* SYNC 14aa2e13 (app.c 3931-3935): resetting inline would make noise_ctrl_disconnect() wait for its own
             * task; hand it to the supervisor loop instead (an unpair keeps Wi-Fi). */
            ESP_LOGE(TAG, "server unpair worker unavailable; deferring reset");
            atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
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

/* SYNC 14aa2e13, app.c 692 endpoints_from_store(): the server addresses in RAM, from the store (the default where
 * none is saved, or where muse_server_hosts.h doesn't allow the stored one). */
static void endpoints_from_store(void) {
    char url[256] = {0};
    bool have = config_get_str("api_url_v2", url, sizeof(url)) && muse_server_api_allowed(url);
    vm_api_set_base_url(have ? url : NULL);
    url[0] = '\0';
    have = config_get_str("noise_host", url, sizeof(url)) && muse_server_noise_allowed(url);
    noise_ctrl_set_host(have ? url : NULL);
}

/* SYNC 093f5309, app.c @093 1205 clear_setup_credentials(): what a reset erases, by scope (setup_reset_scope_t
 * above). Also resets the refusal backoff. */
static bool clear_setup_credentials(setup_reset_scope_t scope) {
    auth_lock_take();
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_vm_auth_refusals = 0;
    bool cleared;
    switch (scope) {
        case SETUP_RESET_KEEP_DEVICE_KEY:
            cleared = config_unpair_until_restart(); /* Wi-Fi included, writes held until the restart */
            break;
        case SETUP_RESET_FAILED_SETUP:
            cleared = config_clear_failed_setup();   /* the setup's network kept */
            break;
        case SETUP_RESET_UNPAIR:
        default:
            cleared = config_clear_setup();          /* the device key and Wi-Fi included */
            break;
    }
    auth_lock_give();
    if (!cleared) ESP_LOGE(TAG, "setup credential deletion could not be verified");
    return cleared;
}

/* Setup-failure cleanup, app.c @093 setup_wipe_to_clean(SETUP_RESET_FAILED_SETUP): the pairing goes, the network
 * the setup saved stays.
 * Port difference kept from before the syncs: upstream's setup_wipe_to_clean() first runs setup_disconnect_to_clean()
 * (VM session, endpoints, Wi-Fi link down); here a FAILED SETUP leaves the Wi-Fi link up ("the bench board keeps its
 * Wi-Fi so the test host can reach it", P5). The VM session is forgotten, as upstream (c534541c). */
static bool setup_wipe_after_failed_setup(void) {
    noise_ctrl_forget();
#if CONFIG_HOMEHUB_TUNNEL
    tunnel_link_down();
#endif
    vm_api_set_base_url(NULL);
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
    diagnostic_log_clear(); /* upstream clears it in setup_disconnect_to_clean(), which this path does not run */
#endif
    return clear_setup_credentials(SETUP_RESET_FAILED_SETUP);
}

/* app.c @093 5155 confirmed_idle_end() (bc14c5bf, #642: tell the phone when a setup times out). */
static void confirmed_idle_end(uint32_t session_generation) {
    ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
    vTaskDelay(pdMS_TO_TICKS(100));
    ble_server_disconnect_pairing_session(session_generation);
}

/* SYNC 093f5309, app.c @093 1544 setup_fail_for_session(), the Wi-Fi Link branch without a deferred owner unpair
 * (this port finishes a boot's unpair on the supervisor before any setup can run: see link_boot_task).
 * `reason` (e17c7c38, #601) says why, for wifi_failed: "not_found", "wrong_password", "unsupported_security",
 * "no_ip", "timeout", "muse_unreachable", or "". */
static void setup_fail_for_session(const char *stage, const char *status, const char *reason,
                                   uint32_t session_generation) {
    ESP_LOGW(TAG, "pairing failed at stage '%s' (%s); wiping partial state for clean re-pair", stage, status);
    bool cleared = setup_wipe_after_failed_setup();
    /* Any failure: the servers in RAM are the stored ones again (the defaults after the wipe). app.c 999 */
    endpoints_from_store();
    const char *reported_status = cleared ? status : "error_storage";
    setup_window_lock_take();
    if (session_generation != 0 && !link_pairing_session_is_current(session_generation)) {
        setup_window_lock_give();
        return;
    }
    setup_stage_set("failed");
    led_status_set_state(LED_STATE_ERROR); /* upstream app.c 627 */
    setup_window_lock_give();
    if (session_generation != 0) {
        ble_server_send_pairing_status_reason(reported_status, cleared ? reason : "", session_generation);
    } else {
        ble_server_send_status(reported_status);
    }
    if (strcmp(stage, "wifi") == 0) {
        setup_window_lock_take();
        if (!link_pairing_extend_provisioning_deadline(session_generation)) {
            // The attempt outlasted its provisioning window, its idle limit long
            // passed: the session ends as that limit ends one (the sealed
            // pairing_confirm_timeout, then a disconnect), never left open with
            // no answer.
            bool ends = session_generation != 0 && link_pairing_session_is_current(session_generation);
            setup_window_lock_give();
            if (ends) {
                ESP_LOGW(TAG, "the setup attempt outlasted its provisioning window: the session ends");
                confirmed_idle_end(session_generation);
            }
            return;
        }
        // Kept for a retry, which renews its window as it starts (on_provision()).
        if (!link_pairing_session_committed(session_generation)) s_retry_session = session_generation;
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
    setup_fail_for_session("pairing", "auth_failed", "", session_generation);
    return false;
}

static void shutdown_ble_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    ble_server_stop_advertising(false); /* upstream non-companion build: full shutdown; bench keeps the stack */
    vTaskDelete(NULL);
}

/* SYNC 093f5309, app.c @093 1765 finish_staged_commit(): a Wi-Fi setup's commit from its staged mark's "commit"
 * on (commit_setup(), or a boot that finds it cut short): what was set by hand goes (nothing on this product:
 * owner_data stand-ins), then the setup marker, then the staged mark. */
static bool finish_staged_commit(const char *why) {
    if (!(owner_data_forget_unowned(why) && owner_data_forget_late(false))) return false;
    if (!forget_owner_live()) return false;
    if (!config_mark_setup_complete()) return false;
    (void)config_erase_key(SETUP_STAGED_KEY); // committed: the marker wins over it at boot
    return true;
}

/* app.c @093 1788 commit_setup(), the non-gadget branch. Runs under the pairing lock
 * (link_pairing_commit_provisioning): its staged mark says the commit began first - a cut before that and the boot
 * drops the staged credentials (setup_boot.h); a cut after it and the boot finishes the setup. */
static bool commit_setup(void) {
    if (!config_mark_setup_committing()) return false;
    if (!finish_staged_commit("Link setup")) return false;
    atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel); /* setup_committed() */
    return true;
}

/* SYNC 093f5309, app.c @093 1903: commits the setup; auth_ok goes out once that holds, before BLE stops (before
 * this sync auth_ok was sent first and the commit followed). */
static bool complete_setup_and_stop_ble(const char *reason, uint32_t session_generation) {
    if (session_generation != 0) {
        if (!link_pairing_commit_provisioning(session_generation, commit_setup)) return false;
        ble_server_send_pairing_status("auth_ok", session_generation);
    } else if (!config_mark_setup_complete()) {
        ESP_LOGW(TAG, "failed to mark setup complete");
    } else {
        atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel); // a new pairing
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

/* app.c @093 981 remember_joined_wifi(). Upstream passes 0 ("not hidden") when the access point joined broadcasts
 * its name (wifi_mgr_joined_ap_broadcasts) and WIFI_KNOWN_HIDDEN_UNKNOWN otherwise; this port's stand-in for
 * "broadcasts" is "the cached scan list shows it". */
static bool remember_joined_wifi(const char *ssid, const char *password, wifi_known_auth_t auth) {
    if (!wifi_known_remember(ssid, password, auth,
                             wifi_mgr_cached_scan_has(ssid) ? 0 : WIFI_KNOWN_HIDDEN_UNKNOWN)) {
        ESP_LOGW(TAG, "failed to save wifi network");
        return false;
    }
    return true;
}

/* app.c @093 693 owe_kept() */
static wifi_known_auth_t owe_kept(wifi_known_auth_t saved, wifi_known_auth_t heard) {
    return saved == WIFI_KNOWN_AUTH_OWE && heard == WIFI_KNOWN_AUTH_OPEN ? WIFI_KNOWN_AUTH_OWE : heard;
}

/* app.c @093 2931 save_setup_endpoints() / 2951 save_setup_vm() */
static bool save_setup_endpoints(const char *api_url, const char *api_url_v2, const char *noise_host) {
    bool api_saved = api_url && *api_url ? config_set_str("api_url", api_url) : config_erase_key("api_url");
    bool api_v2_saved = api_url_v2 && *api_url_v2 ? config_set_str("api_url_v2", api_url_v2)
                                                   : config_erase_key("api_url_v2");
    bool noise_saved = noise_host && *noise_host ? config_set_str("noise_host", noise_host)
                                                  : config_erase_key("noise_host");
    if (!api_saved || !api_v2_saved || !noise_saved) return false;
    vm_api_set_base_url(api_url_v2);
    noise_ctrl_set_host(noise_host);
    return true;
}
static bool save_setup_vm(const char *preferred_vm_id) {
    return preferred_vm_id && *preferred_vm_id ? config_set_str("setup_vm", preferred_vm_id)
                                               : config_erase_key("setup_vm");
}

static void heap_note(const char *label) {
    printf("[p5] heap %s: %u free, %u min, ocram_largest %u, wram_largest %u\r\n", label, (unsigned)kfree_size(0),
           (unsigned)heap_caps_get_minimum_free_size(0), (unsigned)hl_heap_ocram_largest(),
           (unsigned)hl_heap_wram_largest());
}

/* SYNC 093f5309: upstream on_provision (app.c @093 3179), the Wi-Fi Link path (no gadget BLE audio, no OTA round,
 * no device key, PAIR_THEN_RESTART off). Order of operations as upstream; what is left out is marked SYNC-TODO. */
static void on_provision(const char *ssid, const char *password, wifi_known_auth_t auth, const char *access_token,
                         const char *refresh_token, const char *username, const char *ota_url, bool ota_force,
                         const char *api_url, const char *api_url_v2, const char *noise_host,
                         const network_proxy_config_t *proxy, const device_key_binding_t *device_key,
                         const char *preferred_vm_id, uint32_t session_generation) {
    (void)ota_force;
    /* SYNC 14aa2e13 (#437): hl_ble_server.c refuses a setup that asks for a proxy (error_invalid_proxy), so `proxy`
     * is NULL or type OFF here; upstream's wifi_known_set_proxy()/network_proxy_set_active() are not called.
     * SYNC-TODO: store/apply the proxy if Home Link ever gets a proxy transport. */
    (void)proxy;
    /* CONFIG_HOMEHUB_DEVICE_KEY_AUTH is off: hl_ble_server.c always passes NULL (upstream ignores the fields then). */
    (void)device_key;
    if (session_generation == 0) return;
    printf("[p5] provision_v2 (gen %lu): ssid=%s pw=%s auth=%d access=%s refresh=%s user=%s ota=%s api=%s api2=%s "
           "noise=%s vm=%s\r\n",
           (unsigned long)session_generation, ssid && *ssid ? "set" : "-", password && *password ? "set" : "-",
           (int)auth, access_token && *access_token ? "set" : "-", refresh_token && *refresh_token ? "set" : "-",
           username && *username ? "set" : "-", ota_url && *ota_url ? "set" : "-", api_url && *api_url ? "set" : "-",
           api_url_v2 && *api_url_v2 ? "set" : "-", noise_host && *noise_host ? "set" : "-",
           preferred_vm_id && *preferred_vm_id ? "set" : "-");
    if (!operation_gate_take(0, "BLE provision")) {
        ble_server_send_pairing_status("error_operation_in_progress", session_generation);
        return;
    }
    heap_note("at provision");
    if (!link_pairing_provisioning_session_valid(session_generation)) goto done;

    // A setup marker that can't be read (config_setup_t): no setup, first or again, lands on what may be an owner's.
    if (config_setup_state() == CONFIG_SETUP_UNKNOWN) {
        ESP_LOGW(TAG, "provision refused: the setup marker can't be read");
        ble_server_send_pairing_status("error_storage", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
        goto done;
    }
    // A retry after a failed Wi-Fi join starts with the whole provisioning window from now (fe15e98c).
    setup_window_lock_take();
    bool retry = session_generation == s_retry_session;
    if (retry) s_retry_session = 0;
    setup_window_lock_give();
    if (retry && !link_pairing_extend_provisioning_deadline(session_generation)) goto done;

    setup_stage_set("wifi");
    ble_server_send_pairing_status("wifi_connecting", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    led_status_set_state(LED_STATE_WIFI_CONNECTING);
    /* SYNC-TODO(wifi trial): upstream first settles a revert owed by a cut-short re-setup
     * (wifi_known_trial_revert_owed) and later puts this setup's network on trial; not ported. */
    /* The network's kind (a27979bd, #657): the app's word for it when it sends one, else secured with a password and
     * the device's own scan without one. A password that doesn't fit the kind, a kind this firmware can't join, or
     * no password for a network the scan doesn't show open: not joined, and the phone hears why. Port difference:
     * upstream also answers SAE (WPA3-only) from its scans; this port's scans can't tell, so a password network is
     * PSK unless it was saved as SAE or the app says so (the BL supplicant negotiates WPA2/WPA3 either way). */
    bool saved_there = false;
    wifi_known_auth_t saved = WIFI_KNOWN_AUTH_UNKNOWN;
    if (!wifi_known_lookup(ssid, &saved_there, &saved)) {
        ESP_LOGW(TAG, "the saved Wi-Fi networks can't be read: not joining another");
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
    wifi_known_auth_t kind = auth != WIFI_KNOWN_AUTH_UNKNOWN ? auth
                             : *password ? (saved == WIFI_KNOWN_AUTH_SAE ? WIFI_KNOWN_AUTH_SAE : WIFI_KNOWN_AUTH_PSK)
                             : saved == WIFI_KNOWN_AUTH_PSK || saved == WIFI_KNOWN_AUTH_SAE ? saved
                             : owe_kept(saved, wifi_mgr_network_auth(ssid));
    if (!wifi_known_auth_fits(kind, password) || !wifi_mgr_joins(kind)) {
        ESP_LOGW(TAG, "%s: not joining it", kind == WIFI_KNOWN_AUTH_UNKNOWN ? "no network by that name heard"
                                            : !wifi_mgr_joins(kind) ? "this build can't join that kind of network"
                                            : "the network and its password don't go together");
        setup_fail_for_session("wifi", "wifi_failed",
                               kind == WIFI_KNOWN_AUTH_UNKNOWN ? "not_found" : "unsupported_security",
                               session_generation);
        goto done;
    }
    if (!wifi_mgr_connect(ssid, password, kind, WIFI_CONNECT_TIMEOUT_MS)) {
        setup_fail_for_session("wifi", "wifi_failed", wifi_mgr_last_join_failure(), session_generation);
        goto done;
    }
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ble_server_send_pairing_status("wifi_connected", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    led_status_set_state(LED_STATE_WIFI_CONNECTED);
    /* SYNC-TODO(wifi trial): upstream save_setup_wifi() snapshots the saved networks first and a setup that does not
     * commit puts them back; here the joined network is saved and stays saved if the setup then fails (it did before
     * this sync too). A network that can't be saved fails the setup, as upstream. */
    if (!remember_joined_wifi(ssid, password, kind)) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
    note_wifi_ssid(ssid);
    if (ota_url && *ota_url) ESP_LOGW(TAG, "ota_url ignored (no OTA on this product)");
    config_erase_key("vm_url");

    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("auth");
    atomic_store(&s_setup_credentials_on_trial, true); // until done: below
    /* What this setup stores from here is staged until its commit: boot drops it, never taking saved tokens and
     * Wi-Fi without the marker for a pair from older firmware (setup_boot.h). */
    if (!config_mark_setup_staged()) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
    if (!accept_pairing_credentials(access_token, refresh_token, username)) {
        setup_fail_for_session("auth", "auth_failed", "", session_generation);
        goto done;
    }
    // Endpoints only with this setup's stored credentials; the VM setup named goes with them.
    if (!save_setup_endpoints(api_url, api_url_v2, noise_host) || !save_setup_vm(preferred_vm_id)) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }

    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("vm");
    // The new tokens are for the id this setup offered: register with it. done: puts the id in use back.
    noise_ctrl_set_node_id(identity_setup_node_id());
    heap_note("before TLS");
    int64_t asked_at = esp_timer_get_time();
    if (!connect_preferred_vm_with_gate_held(session_generation)) {
        heap_note("after TLS (fail)");
        // Muse asked over this network and not heard at all (a captive portal's): the network's failure, which the
        // phone can answer with another network. One that answered and refused is the setup's own.
        if (vm_api_last_request_us() >= asked_at && vm_api_last_answer_us() < asked_at) {
            setup_fail_for_session("wifi", "wifi_failed", "muse_unreachable", session_generation);
        } else {
            setup_fail_for_session("vm", "auth_failed", "", session_generation);
        }
        goto done;
    }
    heap_note("after fetch_vms (Noise session starting)");
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    // auth_ok goes out only once the commit holds (complete_setup_and_stop_ble).
    if (!complete_setup_and_stop_ble("provision", session_generation)) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
    setup_stage_set("done");
    atomic_store(&s_setup_credentials_on_trial, false); // committed: the pairing's now
    /* the Noise session is already starting and may have reported ws_connected */
    hl_led_status_set_unless_connected(LED_STATE_AUTH_OK);
    printf("[p5] PROVISIONED: Wi-Fi + device token + VM list OK; Noise control session started\r\n");
    if (owner_data_restart_owed()) { /* an owner change restarts once auth_ok is out; never set on a first setup */
        vTaskDelay(pdMS_TO_TICKS(2000));
        restart_after_setup_reset("setup after an owner change");
        return;
    }
done:
    atomic_store(&s_setup_credentials_on_trial, false); // committed, or its failure cleaned up
    noise_ctrl_set_node_id(identity_node_id()); /* the id in use, set up or not (upstream) */
    operation_gate_give();
}

/* SYNC 093f5309: ble_ota_cb gained the session generation. No OTA on this product. */
static void on_ota(const char *url, bool force, uint32_t session_generation) {
    (void)url;
    (void)force;
    (void)session_generation;
    ESP_LOGW(TAG, "OTA not supported");
}

static bool reset_setup_with_gate_held(const char *source, setup_reset_scope_t scope, bool *erased);
static bool open_setup_window(const char *reason);

/* Upstream on_unpair (app.c @093 3940, BLE "unpair" action). SYNC 093f5309: SETUP_RESET_UNPAIR - the saved Wi-Fi
 * goes with the pairing, and the device RESTARTS afterwards: config_store holds every config write after an owner
 * reset until the next boot, and upstream restarts whenever an owner's forget ran (owner_data_restart_owed(), always
 * true after a reset). Before this sync the port stayed up and re-advertised. The TEST-ONLY `hl_cloud unpair` uses
 * this too. */
static void on_unpair(void) {
    if (!operation_gate_take(0, "BLE unpair")) {
        ble_server_send_status("error_operation_in_progress");
        return;
    }
    bool erased = false;
    if (!reset_setup_with_gate_held("BLE unpair", SETUP_RESET_UNPAIR, &erased)) {
        if (erased) {
            restart_after_setup_reset("BLE unpair"); // gone but not all of it: back unpaired; the gate stays held
            return;
        }
        operation_gate_give();
        return;
    }
    printf("[p6] BLE unpair: pairing and saved Wi-Fi cleared\r\n");
    if (owner_data_restart_owed()) {
        vTaskDelay(pdMS_TO_TICKS(500)); /* let "unpaired" reach the phone (upstream SETUP_RESTART_DELAY_MS) */
        restart_after_setup_reset("BLE unpair"); // the gate stays held
        return;
    }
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

static void on_btn_short(void) { on_button_short_press("button short-press", button_pressed_after_us()); }

static void on_btn_double(void) { ESP_LOGI(TAG, "button double-press ignored"); }

/* Upstream setup_disconnect_to_clean (app.c 590): drop the VM session, endpoints and Wi-Fi before the erase. */
static void setup_disconnect_to_clean(void) {
    /* SYNC 093f5309 (c534541c, #653), upstream forget_vm_session(): the session ends and nothing of it is kept to
     * resume (noise_ctrl_reconnect() then has nothing to start). */
    noise_ctrl_forget();
#if CONFIG_HOMEHUB_TUNNEL
    tunnel_link_down();
#endif
    vm_api_set_base_url(NULL);
    noise_ctrl_set_host(NULL);
    wifi_mgr_disconnect();
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
    diagnostic_log_clear(); /* app.c 775-777: the support log does not outlive the setup it was recorded under */
#endif
}

#define HL_RESET_GATE_WAIT_MS 15000 /* upstream waits forever; we give up (red) so the button stays usable */

/* Upstream reset_setup_from_control (app.c 2591) -> reset_setup_checked (2554) -> reset_setup_with_gate_held (2208)
 * -> finish_setup_reset_with_gate_held (2195) -> restart_after_setup_reset (2544). Runs on the hl_ui task (long
 * press), on the ws_unpair worker (server unpair, p6.3) or on the supervisor task (deferred unpair after a revoked
 * token, SYNC 14aa2e13).
 * The gate stays held until the reboot so no setup writer can recreate credentials after the verified erase. */
/* Upstream reset_setup_with_gate_held (app.c 2208) + finish_setup_reset_with_gate_held (2195): verified erase,
 * purple, "unpaired" to the phone, pairing session reset. Caller holds the operation gate.
 * SYNC 14aa2e13 (#266): `scope` - an unpair keeps saved Wi-Fi, the 5 s hold forgets it (clear_setup_credentials).
 * Not ported from upstream's version: passcode_forget / forget_owner_links (no passcode, face, or BLE bonds on this
 * port: hl_ble_bl.c does no bonding) and error_report_discard (crash reports are off). */
static bool reset_setup_with_gate_held(const char *source, setup_reset_scope_t scope, bool *erased) {
    if (erased) *erased = false;
    ESP_LOGI(TAG, "%s - reset setup", source);
    /* SYNC 093f5309, app.c @093 3767. The owner's own reset decides a held setup; a revocation's never does. */
    if (scope != SETUP_RESET_KEEP_DEVICE_KEY) config_release_setup_hold();
    setup_stage_set("reset");
    if (config_setup_held() || !owner_data_forget(source, true)) {
        ESP_LOGE(TAG, "%s - the owner data wipe wasn't recorded; reset aborted", source);
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        queue_failed_reset(scope);
        return false;
    }
    setup_disconnect_to_clean();
    bool cleared = clear_setup_credentials(scope);
    if (!cleared) {
        ESP_LOGE(TAG, "%s - setup deletion failed; reset aborted", source);
        printf("[p6] %s: reset FAILED (storage)\r\n", source);
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        // Its record stored (boot finishes it), then a later step failed: only a restart reopens the writes it
        // holds, so the caller restarts. Anything else: writes stay held and the whole reset is queued again.
        if (config_owner_reset_recorded()) {
            if (erased) *erased = true;
            (void)link_events_forget_owner();
        } else {
            queue_failed_reset(scope);
        }
        return false;
    }
    if (erased) *erased = true;
    atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel); /* upstream passcode_forget(): a new pairing */
    bool forgot = owner_data_forget_late(true);
    bool links = forget_owner_live();
    if (!forgot || !links) {
        ESP_LOGE(TAG, "%s - the last owner's saved connectivity history wasn't erased; reset not complete", source);
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        return false; /* *erased is set: the caller restarts all the same */
    }
    /* finish_setup_reset_with_gate_held (app.c @093 3751) */
    setup_window_lock_take();
    advance_confirm_generation_locked();
    setup_window_lock_give();
    led_status_set_state(LED_STATE_UNPAIRED);
    hl_ui_render_now(); /* on the hl_ui task the LED cannot redraw while we block: purple now */
    ble_server_send_status("unpaired");
    link_pairing_reset();
    return true;
}

/* app.c @093 1160 restart_after_setup_reset(). Upstream hands the restart to muse_restart's task after 500 ms; here
 * the calling task waits and resets. Shutdown handlers first (link_events.c registers one), as esp_restart() runs
 * them. SW1 is the BOOT strap: restarting while it is still held would enter the ROM download mode. */
static void restart_after_setup_reset(const char *source) {
    owner_data_sweep_at_restart();
    printf("[p6] %s: restarting (stack free %u B)\r\n", source,
           (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    hl_ui_wait_button_released();
    vTaskDelay(pdMS_TO_TICKS(500)); /* lets the UART and the purple LED show */
    hl_run_shutdown_handlers();
    printf("[p6] %s: restart\r\n", source);
    vTaskDelay(pdMS_TO_TICKS(20));
    bl_sys_reset_por();
}

/* app.c @093 4309 reset_setup_checked() + 4338 reset_setup_from_control(). True: the pairing's erase happened (the
 * device then restarts with the gate still held). Port difference kept: the gate wait is bounded
 * (HL_RESET_GATE_WAIT_MS; upstream waits forever). */
static bool reset_setup_from_control(const char *source, setup_reset_scope_t scope) {
    if (!operation_gate_take(pdMS_TO_TICKS(HL_RESET_GATE_WAIT_MS), source)) {
        ESP_LOGE(TAG, "%s could not acquire the setup operation gate", source);
        printf("[p6] %s: reset refused (operation in progress)\r\n", source);
        led_status_set_state(LED_STATE_ERROR);
        return false;
    }
    bool erased = false;
    (void)reset_setup_with_gate_held(source, scope, &erased);
    if (!erased) {
        operation_gate_give();
        return false;
    }
    printf("[p6] %s: pairing and saved Wi-Fi cleared\r\n", source);
    restart_after_setup_reset(source); /* the gate stays held until the reboot */
    return true;
}

/* Upstream on_button_long_press (app.c @093 5615): the 5 s hold is the user's factory reset. SYNC 093f5309: same
 * scope as every other unpair now (SETUP_RESET_UNPAIR). (muse_bootguard_leave_safe: no SAFE mode on this port.) */
static void on_btn_long(void) { reset_setup_from_control("button long-press", SETUP_RESET_UNPAIR); }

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
                restart_after_setup_reset("device.unpair");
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
     * answering ok/accepted (upstream queue_ws_control, app.c @093 4517).
     * SYNC 093f5309: SETUP_RESET_UNPAIR - the saved Wi-Fi goes too; the owner-data record first; a failure with the
     * reset's record stored restarts (boot finishes it), any other queues the whole reset again. */
    if (action == WS_CONTROL_UNPAIR) {
        if (!owner_data_forget("server unpair", true)) {
            queue_failed_reset(SETUP_RESET_UNPAIR);
            operation_gate_give();
            free_ws_control_args(args);
            return command_error("storage_error", "failed to record the owner data wipe");
        }
        if (!clear_setup_credentials(SETUP_RESET_UNPAIR)) {
            free_ws_control_args(args);
            if (config_owner_reset_recorded()) {
                (void)link_events_forget_owner();
                restart_after_setup_reset("device.unpair (record stored)");
            } else {
                queue_failed_reset(SETUP_RESET_UNPAIR);
                operation_gate_give();
            }
            return command_error("storage_error", "failed to clear setup credentials");
        }
        args->setup_credentials_cleared = true;
        atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel);
        if (!forget_owner_live()) {
            free_ws_control_args(args);
            restart_after_setup_reset("device.unpair (history not erased)");
            return command_error("storage_error", "failed to clear the bonded phones or connectivity history");
        }
    }

    if (hl_task_create_guarded(ws_control_task, "ws_control", 8192, args, 4, NULL) != pdPASS) {
        bool cleared = args->setup_credentials_cleared;
        free_ws_control_args(args);
        if (cleared) {
            /* credentials are gone: keep the gate reserved and restart, as upstream does */
            printf("[p7] device.unpair: no worker; restarting now\r\n");
            restart_after_setup_reset("device.unpair (no worker)");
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

#define WIFI_QUICK_MIN_RSSI (-75)  /* app.c 153: near enough to join without a full scan */
#define WIFI_REJOIN_MS      12000  /* app.c 154: straight to the cached access point, then the rest */

static bool join_saved_wifi(int timeout_ms) {
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return false;
    bool ok = false;
    int n = wifi_known_load(list);
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    /* SYNC 14aa2e13 (#469), upstream join_saved_networks() app.c 590-606: rejoining the network it was on goes
     * straight to the access point cached at that join (wifi_mgr_has_cached_ap), if it was last heard at
     * WIFI_QUICK_MIN_RSSI or better, capped at WIFI_REJOIN_MS or half the time left. A miss drops the cache
     * (wifi_mgr_connect) and the normal loop below follows; the shortcut does not count as a try.
     * (Upstream then probes the saved channel and scans; this port's loop tries the saved networks in saved order,
     * a difference that predates the sync.) */
    if (n > 0 && wifi_mgr_has_cached_ap(list->nets[0].ssid, list->nets[0].auth, WIFI_QUICK_MIN_RSSI)) {
        int ms = (int)((deadline - esp_timer_get_time()) / 1000) / 2;
        ESP_LOGI(TAG, "joining saved network %s", list->nets[0].ssid);
        ok = wifi_mgr_connect(list->nets[0].ssid, list->nets[0].password, list->nets[0].auth,
                              ms < WIFI_REJOIN_MS ? ms : WIFI_REJOIN_MS);
        if (ok) note_wifi_ssid(list->nets[0].ssid);
        else ESP_LOGW(TAG, "couldn't join %s", list->nets[0].ssid);
    }
    for (int k = 0; k < n && !ok; k++) {
        int left = (int)((deadline - esp_timer_get_time()) / 1000);
        if (left < 3000) break;
        int share = left / (n - k);
        if (share < 15000) share = left < 15000 ? left : 15000;
        ESP_LOGI(TAG, "joining saved network %s", list->nets[k].ssid);
        /* SYNC 093f5309 (#657): each saved network is joined as the kind it was saved as (wifi_known derives the
         * kind of a record saved before kinds were kept from its password; one whose kind isn't known is never
         * joined - wifi_mgr_connect refuses it). */
        ok = wifi_mgr_connect(list->nets[k].ssid, list->nets[k].password, list->nets[k].auth, share);
        if (ok) {
            note_wifi_ssid(list->nets[k].ssid);
            if (k > 0) wifi_known_remember(list->nets[k].ssid, list->nets[k].password, list->nets[k].auth, -1);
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

/* SYNC 14aa2e13 (#474), upstream link_keep_wifi() app.c 3552-3594: a paired Link whose boot join found no saved
 * network (the router still starting after a power cut, say) has nothing else to rejoin it: wifi_mgr only reconnects
 * after a first association. The supervisor looks again, backing off 30 s -> 5 min, until one works; from then on
 * wifi_mgr keeps it. Upstream joins inline on its app task; here the join runs on the cloud_conn worker (the
 * supervisor task has a 4 KB stack), so the bookkeeping is file-scope and the worker updates it. */
#define LINK_WIFI_RETRY_MIN_US (30LL * 1000 * 1000)
#define LINK_WIFI_RETRY_MAX_US (5LL * 60 * 1000 * 1000)
#define LINK_WIFI_JOIN_TIMEOUT_MS 20000
static atomic_bool s_wifi_joined_once = ATOMIC_VAR_INIT(false);
static int64_t s_wifi_next_try_us;                       /* written by the worker, read by the supervisor */
static int64_t s_wifi_backoff_us = LINK_WIFI_RETRY_MIN_US;

#define CLOUD_CONN_BOOT      ((void *)0) /* boot: join a saved network, then connect the VM (upstream app_run) */
#define CLOUD_CONN_KEEP_WIFI ((void *)1) /* link_keep_wifi(): join only */

static void keep_wifi_join(void) {
    int64_t now = esp_timer_get_time();
    if (!operation_gate_take(0, "Wi-Fi rejoin")) return; /* upstream: try again next heartbeat, no backoff step */
    hl_led_status_set_unless_connected(LED_STATE_WIFI_CONNECTING); /* upstream joins with led = true */
    bool joined = join_saved_wifi(LINK_WIFI_JOIN_TIMEOUT_MS);
    operation_gate_give();
    if (joined) {
        atomic_store(&s_wifi_joined_once, true);
        hl_led_status_set_unless_connected(LED_STATE_WIFI_CONNECTED);
        printf("[p5] Wi-Fi rejoin: joined\r\n");
        return;
    }
    hl_led_status_set_unless_connected(LED_STATE_ERROR);
    s_wifi_next_try_us = now + s_wifi_backoff_us;
    printf("[p5] Wi-Fi rejoin: not joined; next try in %lld s\r\n", (long long)(s_wifi_backoff_us / 1000000));
    s_wifi_backoff_us = s_wifi_backoff_us * 2 > LINK_WIFI_RETRY_MAX_US ? LINK_WIFI_RETRY_MAX_US : s_wifi_backoff_us * 2;
}

static void cloud_conn_task(void *arg) {
    if (arg == CLOUD_CONN_KEEP_WIFI) {
        keep_wifi_join();
        printf("[p5] cloud_conn stack free %u B\r\n", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
        atomic_store(&s_cloud_conn_busy, false);
        vTaskDelete(NULL);
    }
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
    if (joined) atomic_store(&s_wifi_joined_once, true);
    printf("[p5] cloud_conn stack free %u B\r\n", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    atomic_store(&s_cloud_conn_busy, false);
    vTaskDelete(NULL);
}

static void start_cloud_conn(void *mode) {
    if (atomic_exchange(&s_cloud_conn_busy, true)) return;
    /* 12 KB: two TLS handshakes (refresh + fetch_vms) run on this stack; 8 KB left only ~2 KB in P5.3.
     * Guarded (OCRAM check): a refusal takes the failure path below and the supervisor retries. */
    if (hl_task_create_guarded(cloud_conn_task, "cloud_conn", 12288, mode, 5, NULL) != pdPASS) {
        atomic_store(&s_cloud_conn_busy, false);
        ESP_LOGE(TAG, "cloud_conn task create failed");
    }
}

/* Supervisor tick (upstream link_keep_wifi(), called from the heartbeat). */
static void link_keep_wifi(void) {
    if (wifi_mgr_is_connected()) {
        atomic_store(&s_wifi_joined_once, true);
        s_wifi_backoff_us = LINK_WIFI_RETRY_MIN_US;
        return;
    }
    if (atomic_load(&s_wifi_joined_once) || !config_setup_complete()) return;
    if (atomic_load(&s_cloud_conn_busy)) return; /* the boot join or a previous rejoin is still running */
    if (esp_timer_get_time() < s_wifi_next_try_us) return;
    start_cloud_conn(CLOUD_CONN_KEEP_WIFI);
}

/* SYNC 14aa2e13 (wifi_mgr.c event_handler: link_events_record(LINK_EVENT_WIFI_UP/DOWN)). Upstream records from the
 * Wi-Fi event handler; on this port that handler runs with the scheduler suspended and link_events_record() takes a
 * mutex, so the supervisor polls the IP state once a second instead. A drop shorter than the poll period is not
 * recorded, and there is no RSSI in the detail (the BL disconnect event carries none). */
unsigned hl_wifi_mgr_last_disconnect_reason(void); /* port/hl_wifi_mgr.c */
void hl_wifi_mgr_note_ip_up(void);                 /* port/hl_wifi_mgr.c: cache the joined AP (#469) */
static void link_wifi_events_poll(void) {
    static bool has_ip;
    static int64_t ip_lost_us;
    bool up = wifi_mgr_is_connected();
    if (up && !has_ip) {
        has_ip = true;
        hl_wifi_mgr_note_ip_up();
        if (ip_lost_us) {
            link_events_record(LINK_EVENT_WIFI_UP, "got IP after %llus without Wi-Fi",
                               (unsigned long long)((esp_timer_get_time() - ip_lost_us) / 1000000));
        } else {
            link_events_record(LINK_EVENT_WIFI_UP, "got IP");
        }
    } else if (!up && has_ip) {
        has_ip = false;
        ip_lost_us = esp_timer_get_time();
        link_events_record(LINK_EVENT_WIFI_DOWN, "bl reason=%u (polled)", hl_wifi_mgr_last_disconnect_reason());
    }
}

/* Upstream enter_advertising_state (app.c 1981): always-on advertising while unpaired. */
static void enter_advertising_state(const char *reason) {
    if (!config_setup_unset()) return; /* SYNC 093f5309: set up, or a marker that can't be read */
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

/* Upstream open_setup_window (app.c @093 5544): no timeout upstream either. */
static bool open_setup_window(const char *reason) {
    if (!config_setup_unset()) {
        ESP_LOGI(TAG, "%s ignored; %s", reason,
                 config_credentials_withheld() ? "the setup waits for the next boot" : "setup already complete");
        return false;
    }
    printf("[p6] %s: open setup window (BLE advertising)\r\n", reason);
    if (!start_ble_setup_server_if_needed()) return false;
    enter_advertising_state(reason);
    return true;
}

/* ---- SYNC 093f5309: boot helpers, upstream app.c @093 3832-3921 ------------------------------------------------ */
/* app.c @093 3897 boot_setup_reading(): unknown holds the setup until the restart. */
static config_setup_t boot_setup_reading(void) {
    config_setup_t setup = config_setup_state();
    if (setup == CONFIG_SETUP_UNKNOWN) {
        ESP_LOGW(TAG, "the setup marker can't be read at boot; held for the next boot");
        config_hold_setup();
    }
    return setup;
}

/* app.c @093 3911 boot_key(): there (its value in `value`), verifiably absent, or neither. */
static config_key_lookup_t boot_key(const char *key, char *value, size_t cap) {
    value[0] = '\0';
    config_key_lookup_t entry = config_key_lookup(key);
    if (entry == CONFIG_KEY_FOUND && !config_get_str(key, value, cap)) {
        value[0] = '\0';
        return CONFIG_KEY_LOOKUP_ERROR;
    }
    return entry;
}

/* app.c @093 3832 forget_owner_unpaired(): a boot's unpair, once - the pairing with its saved Wi-Fi
 * (config_unpair(), the device key kept), writes held from there to the restart. */
static bool forget_owner_unpaired(const char *why) {
    if (config_setup_held() || !owner_data_forget(why, true)) {
        ESP_LOGE(TAG, "%s: the owner data wipe wasn't recorded", why);
        return false;
    }
    if (!config_unpair_until_restart()) {
        ESP_LOGE(TAG, "%s: setup deletion could not be verified", why);
        return false;
    }
    (void)owner_data_forget_late(true);
    if (!forget_owner_live()) ESP_LOGE(TAG, "%s: the saved connectivity history wasn't erased", why);
    return true;
}

/* app.c @093 3854 boot_forget_owner() + 3881 unusable_setup_at_boot() (no OTA image to keep first on this product).
 * UNPAIRED is never returned to the caller on this port: the restart happens inside. */
typedef enum { UNUSABLE_SETUP_UNPAIRED, UNUSABLE_SETUP_DEFERRED, UNUSABLE_SETUP_KEPT } unusable_setup_t;
static unusable_setup_t unusable_setup_at_boot(const char *why) {
    ESP_LOGW(TAG, "%s at boot; unpairing for a fresh setup", why);
    printf("[p5] boot: %s; unpairing (pairing and saved Wi-Fi) for a fresh setup\r\n", why);
    config_hold_writes_until_restart();
    bool done = forget_owner_unpaired(why);
    for (int i = 0; !done && config_writers_active() && i < 50; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
        done = forget_owner_unpaired(why);
    }
    if (!done) {
        /* Never a restart for an erase that keeps failing (a boot loop): writes stay held, no saved network is
         * joined, and the supervisor finishes it. */
        atomic_store_explicit(&s_boot_unpair_pending, true, memory_order_release);
        return UNUSABLE_SETUP_KEPT;
    }
    restart_after_setup_reset(why); // writes held until it
    return UNUSABLE_SETUP_UNPAIRED;
}

/* app.c @093 4373 run_deferred_resets(), on the supervisor (upstream: the app task's heartbeat): a boot's unpair
 * that couldn't finish, then an unpair, then a revoked token's. One that didn't go through stays queued and is tried
 * again with a growing wait (0, 1, 3, ... 63, then 64 supervisor ticks of 1 s; upstream: heartbeat ticks of 5 s).
 * SYNC-TODO(revoked check): see defer_unpair_after_revocation(). */
static void run_deferred_resets(void) {
    static unsigned failures, wait;
    if (wait) {
        wait--;
        return;
    }
    bool boot_unpair = atomic_load_explicit(&s_boot_unpair_pending, memory_order_acquire);
    bool unpair = !boot_unpair && atomic_exchange_explicit(&s_unpair_pending, false, memory_order_acq_rel);
    bool revoked = !boot_unpair && atomic_exchange_explicit(&s_token_revoked_reset_pending, false, memory_order_acq_rel);
    if (!boot_unpair && !unpair && !revoked) return;
    bool done;
    if (boot_unpair) {
        done = operation_gate_take(pdMS_TO_TICKS(HL_RESET_GATE_WAIT_MS), "boot unpair")
               && forget_owner_unpaired("an unpair a boot couldn't finish");
        if (done) {
            atomic_store_explicit(&s_boot_unpair_pending, false, memory_order_release);
            restart_after_setup_reset("boot unpair"); // the gate stays held
        } else {
            operation_gate_give();
        }
    } else if (unpair) {
        done = reset_setup_from_control("deferred unpair", SETUP_RESET_UNPAIR); // covers a revoked token's
    } else {
        config_hold_writes_until_restart();
        done = reset_setup_from_control("device token revoked", SETUP_RESET_KEEP_DEVICE_KEY);
    }
    if (done) {
        failures = 0;
        return;
    }
    if (unpair) atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
    if (revoked) atomic_store_explicit(&s_token_revoked_reset_pending, true, memory_order_release);
    failures++;
    wait = failures < 7 ? (1u << (failures - 1)) - 1 : 64;
    ESP_LOGE(TAG, "a deferred reset didn't go through (%u); trying again in %u heartbeat ticks", failures, wait + 1);
}

static void link_boot_task(void *arg) {
    (void)arg;
    while (!hl_wifi_fw_ready) vTaskDelay(pdMS_TO_TICKS(50));
    vTaskDelay(pdMS_TO_TICKS(200));
    hl_link_app_init();
    wifi_mgr_init();

    /* SYNC 093f5309: upstream app_run() boot rules, app.c @093 7073-7262, with CONFIG_HOMEHUB_WIFI_SSID empty,
     * WIFI_WITHOUT_PAIRING 0, GADGET_PROOF 0 and no OTA (ota_pending_verify false). The decision table itself is
     * upstream's setup_boot.h (verbatim, host-tested upstream). */
    bool setup_complete = boot_setup_reading() == CONFIG_SETUP_DONE;
    bool provisioned = config_is_provisioned();
    char probe_ssid[33];
    config_key_lookup_t ssid_entry = boot_key("ssid", probe_ssid, sizeof(probe_ssid));
    bool have_wifi = (ssid_entry == CONFIG_KEY_FOUND && probe_ssid[0]) || ssid_entry == CONFIG_KEY_LOOKUP_ERROR;
    bool credentials_absent = setup_complete && !provisioned
        && config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND
        && config_key_lookup("auth_token") == CONFIG_KEY_NOT_FOUND;
    char skip[8];
    config_key_lookup_t skip_entry = boot_key("setup_wifi", skip, sizeof(skip));
    bool wifi_skipped = skip_entry == CONFIG_KEY_FOUND && !strcmp(skip, "skipped"); /* never set on Home Link */
    config_key_lookup_t staged = config_key_lookup(SETUP_STAGED_KEY);
    bool commit_owed = false;        /* a setup cut short once its commit began: finished here, never dropped */
    bool staged_over_owner = false;  /* a staged mark beside the setup marker */
    if (!config_setup_held() && staged == CONFIG_KEY_FOUND) { // never on a held setup
        char mark[8] = {0};
        bool committing = !config_get_str(SETUP_STAGED_KEY, mark, sizeof(mark)) || !strcmp(mark, SETUP_STAGED_COMMITTING);
        commit_owed = !setup_complete && committing;
        staged_over_owner = setup_complete && !committing;
        if (commit_owed && !strcmp(mark, SETUP_STAGED_COMMITTING)) {
            ESP_LOGW(TAG, "a setup's commit was cut short; finishing it");
            if (finish_staged_commit("a setup's commit cut short")) {
                setup_complete = true;
                commit_owed = false;
                staged = config_key_lookup(SETUP_STAGED_KEY);
            }
        }
    }
    setup_boot_action_t boot_action = setup_boot_action(setup_complete, provisioned, have_wifi, credentials_absent,
                                                        false, false, false, wifi_skipped, false,
                                                        setup_complete ? staged_over_owner
                                                                       : staged == CONFIG_KEY_FOUND && !commit_owed);
    if (staged == CONFIG_KEY_LOOKUP_ERROR && boot_action == SETUP_BOOT_MARK_COMPLETE) boot_action = SETUP_BOOT_KEEP;
    if (config_setup_held()) boot_action = SETUP_BOOT_KEEP; // a held setup decides nothing
    if (ssid_entry == CONFIG_KEY_LOOKUP_ERROR && boot_action == SETUP_BOOT_MARK_COMPLETE) {
        ESP_LOGW(TAG, "a pair from before the setup marker, its saved network unreadable at boot; held for the next boot");
        config_hold_setup();
        provisioned = false;
        boot_action = SETUP_BOOT_KEEP;
    }
    if (commit_owed) boot_action = SETUP_BOOT_KEEP; // its tokens stay unused until it's finished (below)
    switch (boot_action) {
        case SETUP_BOOT_MARK_COMPLETE:
            setup_complete = config_mark_setup_complete(); // a pair from firmware before the marker
            break;
        case SETUP_BOOT_CLEAR_OTA_ROUND: /* not reachable: no OTA, ota_pending_verify is always false */
        case SETUP_BOOT_CLEAR_PARTIAL:
            ESP_LOGW(TAG, "partial setup at boot (wifi=%d token=%d); clearing for clean pair", have_wifi, provisioned);
            if (!config_clear_pairing()) ESP_LOGE(TAG, "partial setup deletion could not be verified");
            provisioned = false;
            break;
        case SETUP_BOOT_CLEAR_UNFINISHED: /* a gadget's token-only setup; not reachable on Home Link */
            ESP_LOGW(TAG, "partial token-only setup at boot (token=%d); clearing for a fresh setup", provisioned);
            if (!config_unpair()) ESP_LOGE(TAG, "partial setup deletion could not be verified");
            provisioned = false;
            break;
        case SETUP_BOOT_FINISH_UNPAIR:
            ESP_LOGW(TAG, "an unpair cut short (%s); finishing it",
                     staged_over_owner ? "a setup staged over it" : "setup done but no device credentials");
            setup_complete = unusable_setup_at_boot("an unpair cut short") == UNUSABLE_SETUP_KEPT;
            if (setup_complete && staged_over_owner) config_withhold_credentials();
            provisioned = config_is_provisioned(); // withheld tokens don't count
            break;
        case SETUP_BOOT_CLEAR_NO_WIFI: /* needs WIFI_WITHOUT_PAIRING; not reachable on Home Link */
        case SETUP_BOOT_KEEP:
            break;
    }

    /* A setup this build can't use as stored (app.c @093 7207-7237): no node id = credentials from firmware before
     * ids were stored (the released 0.9.0-rc1 and everything before the first sync), issued for homelink-XXXXXX.
     * This build offers gadget-XXXXXX (MUSE_NODE_ID_PREFIX not defined: identity_unstored_id_usable() is false), so
     * they are never used under another id: the device is unpaired as an unpair does it - its saved Wi-Fi with it -
     * and restarts, then advertises for a new setup. A device set up by a build that stored the id (sync1/sync2:
     * "homelink-XXXXXX") keeps its pairing and that id. */
    bool no_node_id = setup_complete && provisioned && !identity_unstored_id_usable()
        && config_key_lookup("node_id") == CONFIG_KEY_NOT_FOUND;
    if (no_node_id && skip_entry == CONFIG_KEY_LOOKUP_ERROR) {
        ESP_LOGW(TAG, "set up with no node id, its Wi-Fi skip mark or proof key unreadable; held for the next boot");
        config_hold_setup();
        setup_complete = false;
        provisioned = false;
    } else if (no_node_id) {
        if (unusable_setup_at_boot("set up with no node id") != UNUSABLE_SETUP_KEPT) {
            setup_complete = false;
            provisioned = config_is_provisioned(); // withheld tokens don't count
        }
    }
    // A device this boot leaves unset uses no token still in NVS (a staged pair whose mark can't be read, a pair
    // whose setup marker wouldn't write): nothing connects with it until the restart.
    if (!setup_complete && config_is_provisioned()) {
        ESP_LOGW(TAG, "device tokens without a finished setup at boot; unused until the next boot");
        config_withhold_credentials();
        provisioned = false;
    }
    /* boot_finish_late(): owner_data_late_owed() is never true on this port (port/hl_owner_data.c). */

    /* Restore endpoints only after saved setup has been validated or repaired (app.c @093 7249-7262). */
    if (setup_complete && provisioned) {
        char url_buf[256] = {0};
        if (config_get_str("api_url_v2", url_buf, sizeof(url_buf)) && url_buf[0]) vm_api_set_base_url(url_buf);
        if (config_get_str("noise_host", url_buf, sizeof(url_buf)) && url_buf[0]) noise_ctrl_set_host(url_buf);
    } else {
        if (!config_credentials_withheld()) { // withheld, they go or stay with the pair at the next boot
            config_erase_key("api_url");
            config_erase_key("api_url_v2");
            config_erase_key("noise_host");
        }
        vm_api_set_base_url(NULL);
        noise_ctrl_set_host(NULL);
    }
    printf("[p5] boot: setup_complete=%d provisioned=%d saved_wifi=%d\r\n", setup_complete, config_is_provisioned(),
           have_wifi);
    s_setup_stage = setup_complete ? "done" : "idle";
    if (atomic_load(&s_boot_unpair_pending)) {
        /* A boot unpair that did not finish: writes are held, no saved network is joined and no setup window opens;
         * the supervisor below finishes it and restarts (app.c @093 3852-3866, 769). */
        ESP_LOGW(TAG, "a boot unpair is still owed: no Wi-Fi join and no setup window until it is done");
    } else if (!setup_complete && !config_setup_held()) {
        start_ble_setup(); // unpaired devices advertise automatically (upstream)
    } else if (!setup_complete) {
        ESP_LOGW(TAG, "setup held for the next boot: no setup window");
    } else {
        /* Upstream boot path (app.c 4581-4640): join a saved network once, then connect the leased VM once. An
         * unpaired Link keeps its saved networks but joins only while pairing provisions one. */
        start_cloud_conn(CLOUD_CONN_BOOT);
    }

    // Supervisor = upstream's app-task heartbeat (app.c 4658-4694), at a 1 s tick instead of 5 s.
    for (;;) {
        run_deferred_resets();
        link_wifi_events_poll();
        link_keep_wifi();
        /* Paired, but with no VM session: the boot attempt failed (a refusal that keeps the credentials, or the
         * network). Nothing else retries it. It keeps its own floor; the refusal backoff still paces the refreshes
         * (app.c 4682-4693). Port addition: not while the boot connect worker is still running. */
        int64_t now_us = esp_timer_get_time();
        if (!noise_ctrl_is_running() && wifi_mgr_is_connected() && config_is_provisioned()
            && config_setup_complete() && !atomic_load(&s_cloud_conn_busy)
            && !atomic_load(&s_boot_unpair_pending)
            && now_us - s_last_link_session_retry_us >= VM_AUTH_REFRESH_RETRY_INTERVAL_US) {
            s_last_link_session_retry_us = now_us;
            schedule_vm_auth_refresh_for(VM_REFRESH_FOR_MISSING);
        }
#if CONFIG_HOMEHUB_TUNNEL
        tunnel_reconcile();
#endif
        /* SYNC 093f5309 (edd5ca1f), app.c @093 7631: upstream's heartbeat tells the history whether the session is
         * up every 5 s; it saves to / erases from NVS. On this port nothing is ever saved (nvs_get_stats stub), so
         * the tick only keeps its bookkeeping and logs once that the history stays in RAM. Every 5th pass = 5 s. */
        static unsigned persist_div;
        if (++persist_div % 5 == 0) link_events_persist_tick(noise_ctrl_is_connected());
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
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
    /* SYNC 14aa2e13 stage 2: upstream main.c 111-116. Installs the ESP_LOGx capture: from here on every ESP_LOGx
     * line whose tag starts with "link." (except link.heartbeat) is copied into the 16 KB PSRAM ring that
     * bug.report sends. printf() lines ([p5]/[p6]/[hl] ...) do not pass through it. NOTE (not run on a board):
     * the capture formats each line into a 512-byte buffer on the CALLER's stack (diagnostic_log.c). */
    if (!diagnostic_log_init()) {
        ESP_LOGW(TAG, "support log capture disabled: PSRAM unavailable");
    }
#endif
    /* SYNC 14aa2e13: upstream main.c starts the connection-history ring (PSRAM, ~17 KB; without PSRAM
     * link_events_init() fails and recording is a no-op) before the app. */
    if (!link_events_init()) ESP_LOGW(TAG, "link_events_init failed - connection history disabled");
    /* SYNC 14aa2e13 (#414/#221): identity_init() now reads NVS (stored node_id, sdk_token), so the store must be up
     * first - upstream app.c order (config_store_init, then identity_init). The pre-sync port had them swapped. */
    config_store_init();
    /* SYNC 093f5309, app.c @093 6898-6915: finish the owner's durable reset before anything can cache credentials
     * or start radios. Storage faults stay offline and retry without a reboot loop; an empty namespace is a normal
     * first boot. (owner_data_forget_wifi_copies is a stand-in: port/hl_owner_data.c.) */
    while (!config_resume_owner_reset_forgetting(owner_data_forget_wifi_copies)) {
        ESP_LOGE(TAG, "owner reset storage unavailable; keeping networking and setup stopped");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    /* The connectivity history an earlier boot saved while offline (edd5ca1f). Nothing is ever saved on this port
     * (nvs_get_stats stub), so this only enables the bookkeeping and registers the shutdown handler. */
    link_events_restore();
    config_store_set_make_room(link_events_make_room); // the history gives a setting its room
    owner_data_resume();
    identity_init();
    wifi_known_init();
    /* SYNC 14aa2e13 (#414), as upstream app.c: pairing offers the setup id */
    link_pairing_init(identity_setup_node_id(), identity_device_id(), identity_mac(), HL_FW_VERSION,
                      identity_sdk_token());
    vm_api_set_sdk_token(identity_sdk_token());
    {
        char api[256];
        vm_api_set_base_url(config_get_str("api_url_v2", api, sizeof(api)) ? api : NULL);
        char nh[160];
        noise_ctrl_set_host(config_get_str("noise_host", nh, sizeof(nh)) ? nh : NULL);
    }
    noise_ctrl_init(identity_node_id(), identity_ble_name(), on_ws_control_status);
    noise_ctrl_set_vm_unreachable_cb(on_vm_unreachable); /* SYNC 093f5309 (d2d33aff): VM wake */
#if CONFIG_HOMEHUB_TUNNEL
    {
        cJSON_Hooks hooks = { hl_cjson_malloc, free };
        cJSON_InitHooks(&hooks);
    }
    net_discovery_init();
    noise_ctrl_set_command_cb(on_control_command);
#endif
    /* SYNC 14aa2e13 (app.c 4155-4162): whether there is an SDK token, its length and a SHA-256 prefix - never any of
     * its characters (token_fp.h). The pre-sync port printed its first 12 characters here, which the diagnostic log
     * (and so a bug report) would have carried. */
    {
        char sdk_fp[TOKEN_FP_TEXT_LEN];
        ESP_LOGI(TAG, "  SDK token:  %s", token_fp_text(identity_sdk_token(), sdk_fp));
    }
    if (identity_sdk_token_changed_since_pairing(NULL, 0)) {
        ESP_LOGW(TAG, "  Paired with another SDK token, not this one. Pair again in the Muse app to use it.");
    }
    if (!identity_sdk_token()) {
        /* Upstream app.c prints this at pairing_confirmed (BLE-audio boards only). Here it is said once at boot, where
         * the person with the serial cable sees it: the factory image has no token of its own. */
        ESP_LOGW(TAG, "  No SDK token: the Muse app can't finish setup. Store your own: hl_token set mgst_...");
    }
    s_inited = true;
    if (!button_init(on_btn_short, on_btn_double, on_btn_long)) {
        ESP_LOGW(TAG, "button init failed - physical setup reset unavailable");
    }
}

static int hl_pair_cmd(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "confirm")) {
        on_button_short_press("hl_pair confirm (test)", esp_timer_get_time());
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

/* hl_token: the owner's own Muse SDK token, kept on the device. Upstream sdk_token_console.c does this with the line
 * ">sdk_token=mgst_..."; here it is a shell command, with upstream's answers so a flashing page can read them.
 *   hl_token status          where the token in use comes from; never any of its characters
 *   hl_token set mgst_...    check it, store it, answer "@sdk_token ok", restart to use it
 *   hl_token clear           forget the stored one (the build's own, if it has one, is used again), restart
 * Serial only: nothing sent over BLE reaches the shell, so nobody nearby can change a dongle's token.
 * identity.c (upstream, unchanged) reads the stored token first and the build's second. The stored token is not one
 * of the owner's keys in config_store.c, so unpairing and the long-press reset leave it in place. */
#define HL_SDK_TOKEN_KEY "sdk_token" /* identity.c SDK_TOKEN_KEY */

static void restart_for_sdk_token(const char *why) {
    printf("[token] %s: restarting\r\n", why);
    hl_ui_wait_button_released(); /* SW1 is the BOOT strap: a restart while it is held enters the ROM */
    vTaskDelay(pdMS_TO_TICKS(500)); /* lets the answer reach the host */
    hl_run_shutdown_handlers();
    bl_sys_reset_por();
}

static int hl_token_cmd(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "set")) {
        if (!identity_sdk_token_valid(argv[2])) {
            printf("@sdk_token error invalid\r\n");
            return 0;
        }
        if (!identity_set_sdk_token(argv[2])) {
            printf("@sdk_token error storage\r\n");
            return 0;
        }
        printf("@sdk_token ok\r\n");
        restart_for_sdk_token("token stored");
    } else if (argc >= 2 && !strcmp(argv[1], "clear")) {
        char stored[IDENTITY_SDK_TOKEN_LEN + 2];
        bool had = config_get_str(HL_SDK_TOKEN_KEY, stored, sizeof(stored));
        memset(stored, 0, sizeof(stored));
        if (!had) {
            printf("@sdk_token none_stored\r\n");
            return 0;
        }
        if (!config_erase_key(HL_SDK_TOKEN_KEY)) {
            printf("@sdk_token error storage\r\n");
            return 0;
        }
        printf("@sdk_token cleared\r\n");
        restart_for_sdk_token("stored token forgotten");
    } else if (argc >= 2 && !strcmp(argv[1], "status")) {
        char stored[IDENTITY_SDK_TOKEN_LEN + 2];
        bool on_device = config_get_str(HL_SDK_TOKEN_KEY, stored, sizeof(stored)) && identity_sdk_token_valid(stored);
        memset(stored, 0, sizeof(stored));
        char fp[TOKEN_FP_TEXT_LEN];
        printf("@sdk_token status source=%s token=%s paired_with_another=%d\r\n",
               on_device ? "device" : CONFIG_GADGET_SDK_TOKEN[0] ? "build" : "none",
               token_fp_text(identity_sdk_token(), fp), identity_sdk_token_changed_since_pairing(NULL, 0));
    } else {
        printf("usage: hl_token status | set mgst_... | clear   (your own token from gadgets.muse.ai)\r\n");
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
SHELL_CMD_EXPORT_ALIAS(hl_token_cmd, hl_token, hl_token status|set mgst_...|clear - your own Muse SDK token);
