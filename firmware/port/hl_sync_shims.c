/* HomeLink-616 upstream sync (14aa2e13), stage 1: port-side stand-ins for upstream components that the new
 * muse/ files call unconditionally but that Home Link does not build (muse_restart, network_proxy transport,
 * secure_random). Headers are the verbatim upstream ones in third_party/muse_components/.
 *
 * Every function marked SYNC-STUB is an empty / fixed-value implementation. */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_tls.h"
#include "esp_transport.h"
#include "muse_bootguard.h"
#include "muse_wdt.h"
#include "network_proxy.h"
#include "network_proxy_tls.h"
#include "secure_random.h"

#include <FreeRTOS.h>
#include <task.h>

static const char *TAG = "hl_sync";

/* ---- muse_restart: task watchdog (muse_wdt.h) ----------------------------------------------------------------
 * Upstream: with CONFIG_MUSE_GADGET_WDT off "the calls do nothing" (muse_wdt.h). There is no task watchdog
 * wired up on BL616CL, so this is the upstream "option off" behaviour. */
/* SYNC-STUB: no task watchdog; a stuck Link session loop is NOT detected or reset. */
void muse_wdt_add(muse_wdt_user_t u) { (void)u; }
/* SYNC-STUB: see muse_wdt_add. */
void muse_wdt_feed(muse_wdt_user_t u) { (void)u; }
/* SYNC-STUB: see muse_wdt_add. */
void muse_wdt_remove(muse_wdt_user_t u) { (void)u; }

/* ---- muse_restart: boot guard (muse_bootguard.h) --------------------------------------------------------------
 * Upstream: "Without CONFIG_MUSE_BOOTGUARD: always NORMAL". No retained-RAM crash-loop record on this port. */
/* SYNC-STUB: always MUSE_BOOT_NORMAL; no SAFE mode, a crash loop is never escaped automatically. */
muse_boot_mode_t muse_bootguard_mode(void) { return MUSE_BOOT_NORMAL; }

/* ---- network_proxy (#437): HTTP/SOCKS5 proxy is NOT supported on Home Link -------------------------------------
 * network_proxy.c (parse/json/valid/equal/wipe/local_host, pure) is compiled verbatim; what is replaced here is
 * network_proxy_tls.c (transport) - network_proxy_socket.c (the CONNECT/SOCKS5 dialogue) is not built.
 * The active snapshot is real storage so upstream's "proxy configured" checks behave; a configured proxy fails
 * closed (no direct fallback), exactly as upstream documents for an unreachable proxy. */
static network_proxy_config_t s_active; /* zero = NETWORK_PROXY_OFF */

void network_proxy_set_active(const network_proxy_config_t *proxy) {
    if (!proxy) return;
    taskENTER_CRITICAL();
    s_active = *proxy;
    taskEXIT_CRITICAL();
}

void network_proxy_get_active(network_proxy_config_t *out) {
    if (!out) return;
    taskENTER_CRITICAL();
    *out = s_active;
    taskEXIT_CRITICAL();
}

int network_proxy_tls_connect(const char *host, int hostlen, int port, const esp_tls_cfg_t *cfg, esp_tls_t *tls) {
    if (!cfg || !tls || !host || hostlen <= 0 || hostlen > 255) return -1;
    network_proxy_config_t p;
    network_proxy_get_active(&p);
    bool off = p.type == NETWORK_PROXY_OFF;
    network_proxy_wipe(&p, sizeof(p));
    if (off) return esp_tls_conn_new_sync(host, hostlen, port, cfg, tls);
    /* SYNC-STUB: proxy tunnel (network_proxy_open + TLS on the adopted socket) not implemented: refuse. */
    ESP_LOGE(TAG, "network proxy configured but not supported in this build: connection refused");
    return -1;
}

/* SYNC-STUB: no proxy HTTP transport; vm_api.c treats NULL with a proxy configured as VM_API_ERR_FAILED. */
esp_transport_handle_t network_proxy_http_transport(bool use_tls) {
    (void)use_tls;
    return NULL;
}

/* SYNC-STUB: there are no esp_transport objects on this port (network_proxy_http_transport returns NULL). */
esp_err_t esp_transport_destroy(esp_transport_handle_t t) {
    (void)t;
    return ESP_OK;
}

/* ---- secure_random ---------------------------------------------------------------------------------------------
 * Upstream refuses security draws while no radio runs because the ESP RNG is only a TRNG with RF on. Here
 * esp_fill_random() is the BL616CL sec-engine TRNG (bflb_trng_readlen, port/hl_esp_port.c), the same source the
 * SDK's mbedTLS entropy port uses, with or without the radio. So the "radio on" gate is always open.
 * Not a stub in the sense of missing behaviour, but the claim "TRNG needs no RF" is from the SDK usage, not
 * measured. */
bool secure_random_radio_on(void) { return true; }
bool secure_random_ready(void) { return true; }
bool secure_random(void *out, size_t n) {
    if (!out) return false;
    esp_fill_random(out, n);
    return true;
}

/* ==== Upstream sync 3 (093f5309) ================================================================================ */
#include "esp_system.h"
#include "noise_device_key_time.h"

/* ---- noise_device_key_auth: trusted wall-clock time (noise_device_key_time.h) -----------------------------------
 * Upstream noise_device_key_time.c (SNTP + an NVS/RTC time floor) is "Firmware only" and started only with
 * CONFIG_HOMEHUB_DEVICE_KEY_AUTH, which is off here; the three calls below are still linked because link_events.c
 * and noise_control.cpp ask for the time unconditionally. */
/* SYNC-STUB: always NOISE_DEVICE_KEY_TIME_NOT_SYNCED (no SNTP client on this port). Consequences: link_events has
 * no wall clock (events of an earlier boot would read "earlier boot +<S>s"; none are saved on this port anyway),
 * device.health never reports a trusted time, and a device key bound to a VM that must attest could never connect
 * (device-key auth is off, so no such binding can be stored). */
noise_device_key_time_status_t noise_device_key_time_trusted_now(uint64_t *now_unix_s) {
    if (now_unix_s) *now_unix_s = 0;
    return NOISE_DEVICE_KEY_TIME_NOT_SYNCED;
}
/* SYNC-STUB: no time floor is kept; only called after a verified attestation (device-key auth, off). */
void noise_device_key_time_note_authenticated(uint64_t evidence_unix_s) { (void)evidence_unix_s; }

/* ---- ESP-IDF shutdown handlers (esp_system.h) -------------------------------------------------------------------
 * Real registry (up to 4). ESP-IDF runs them inside esp_restart(); this port restarts with bl_sys_reset_por(), so
 * port/hl_link_app.c calls hl_run_shutdown_handlers() right before it does (planned restarts only: a fault reset
 * or the heap guard's reset does not run them, as an ESP-IDF panic would not either). */
#define HL_SHUTDOWN_HANDLERS 4
static shutdown_handler_t s_shutdown[HL_SHUTDOWN_HANDLERS];

esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler) {
    if (!handler) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_ERR_NO_MEM;
    taskENTER_CRITICAL();
    for (int i = 0; i < HL_SHUTDOWN_HANDLERS; i++) {
        if (s_shutdown[i] == handler) {
            err = ESP_ERR_INVALID_STATE; /* ESP-IDF: already registered */
            break;
        }
        if (!s_shutdown[i]) {
            s_shutdown[i] = handler;
            err = ESP_OK;
            break;
        }
    }
    taskEXIT_CRITICAL();
    return err;
}

void hl_run_shutdown_handlers(void) {
    for (int i = HL_SHUTDOWN_HANDLERS - 1; i >= 0; i--) { /* ESP-IDF: reverse order of registration */
        shutdown_handler_t h = s_shutdown[i];
        if (h) h();
    }
}

/* ---- ESP-IDF FreeRTOS additions used by upstream log_tee.c / link_events.c -------------------------------------- */
/* ESP-IDF xPortCanYield(): false in an interrupt or a critical section. Here: false in an interrupt only - the
 * RISC-V port keeps its critical nesting count private. log_tee.c also checks the scheduler state itself, which
 * covers this port's Wi-Fi event callbacks (they run with the scheduler suspended). A line logged from inside a
 * task-level critical section would therefore reach the tee's mutex; none of our code logs there (not verified by a
 * tool, read from code). */
BaseType_t xPortCanYield(void) { return xPortIsInsideInterrupt() ? pdFALSE : pdTRUE; }

/* SYNC-STUB: always NULL. ESP-IDF returns the lowest address of the task's stack; upstream link_events.c
 * save_on_shutdown() uses it to skip the NVS save on a task with too little stack left, and treats NULL as "skip".
 * Consequence: the connectivity history is never saved at a restart - which it would not be anyway on this port
 * (nvs_get_stats stub in port/hl_nvs_lfs.c: the history stays RAM-only). */
uint8_t *xTaskGetStackStart(TaskHandle_t task) {
    (void)task;
    return NULL;
}
