/* HomeLink P2 on-target test: real LittleFS KV ("PSM" partition) under the NVS shim, with the unmodified
 * upstream Muse config_store / wifi_known / diagnostic_log / identity running on top.
 *   p2_test        - full test; writes then cleans up its own keys (namespace "homehub" test keys + wifi list)
 *   p2_persist set - write a marker key, then power-cycle the board
 *   p2_persist get - read the marker back after reboot (proves it reached flash)
 *   p2_persist del - remove the marker */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "FreeRTOS.h"
#include "task.h"
#include "mm.h"
#include "shell.h"

#include "config_store.h"
#include "diagnostic_log.h"
#include "esp_log.h"
#include "identity.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "wifi_known.h"

static int s_fail, s_n;
#define T(cond)                                                                 \
    do {                                                                        \
        s_n++;                                                                  \
        if (!(cond)) {                                                          \
            s_fail++;                                                           \
            printf("[p2]   FAIL line %d: %s\r\n", __LINE__, #cond);              \
        }                                                                       \
    } while (0)

static bool s_ready;

static bool ensure_init(void) {
    if (s_ready) return true;
    TickType_t t0 = xTaskGetTickCount();
    config_store_init();                 /* ESP_ERROR_CHECK aborts if lfs mount/format fails */
    wifi_known_init();
    identity_init();
    printf("[p2] store init (lfs mount/format) %lu ms\r\n", (unsigned long)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    s_ready = true;
    return true;
}

static void section(const char *name, int f0, int n0, TickType_t t0) {
    printf("[p2] %-30s %s  (%d checks, %lu ms)\r\n", name, s_fail == f0 ? "PASS" : "FAIL", s_n - n0,
           (unsigned long)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
}

static int p2_test_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    s_fail = s_n = 0;
    size_t heap0 = kfree_size(0);
    ensure_init();
    char buf[64];
    int f0, n0;
    TickType_t t0;

    f0 = s_fail; n0 = s_n; t0 = xTaskGetTickCount();
    nvs_handle_t h;
    T(nvs_open("homehub", NVS_READWRITE, &h) == ESP_OK);
    size_t len = sizeof buf;
    T(nvs_erase_key(h, "p2_k") == ESP_OK || nvs_erase_key(h, "p2_k") == ESP_ERR_NVS_NOT_FOUND);
    T(nvs_get_str(h, "p2_k", buf, &len) == ESP_ERR_NVS_NOT_FOUND);
    T(nvs_set_str(h, "p2_k", "hello-flash") == ESP_OK && nvs_commit(h) == ESP_OK);
    len = 0;
    T(nvs_get_str(h, "p2_k", NULL, &len) == ESP_OK && len == 12);
    len = 4;
    T(nvs_get_str(h, "p2_k", buf, &len) == ESP_ERR_NVS_INVALID_LENGTH && len == 12);
    len = sizeof buf;
    T(nvs_get_str(h, "p2_k", buf, &len) == ESP_OK && !strcmp(buf, "hello-flash"));
    T(nvs_set_str(h, "p2_k", "x") == ESP_OK);
    len = sizeof buf;
    T(nvs_get_str(h, "p2_k", buf, &len) == ESP_OK && len == 2 && !strcmp(buf, "x"));
    T(nvs_erase_key(h, "p2_k") == ESP_OK && nvs_erase_key(h, "p2_k") == ESP_ERR_NVS_NOT_FOUND);
    T(nvs_set_str(h, "sixteen_chars_ky", "v") == ESP_ERR_NVS_KEY_TOO_LONG);
    nvs_close(h);
    section("NVS shim on LittleFS", f0, n0, t0);

    f0 = s_fail; n0 = s_n; t0 = xTaskGetTickCount();
    T(config_set_str("access_token", "p2-token") && config_set_str("vm_url", "wss://p2"));
    T(config_get_str("access_token", buf, sizeof buf) && !strcmp(buf, "p2-token"));
    T(config_is_provisioned());
    T(config_mark_setup_complete() && config_setup_complete());
    T(config_clear_setup());
    /* SYNC 093f5309: after an owner reset config_store refuses every write until the next boot. TEST-ONLY: this
     * command reopens them the way boot does so the wifi_known section below can write. p2_test erases the pairing
     * and the saved Wi-Fi of the board it runs on (it always erased the pairing): reboot the board afterwards. */
    T(!config_set_str("p2_frozen", "x"));
    T(config_resume_owner_reset());
    T(config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND && config_key_lookup("vm_url") == CONFIG_KEY_NOT_FOUND
      && !config_setup_complete() && !config_is_provisioned());
    section("config_store (upstream)", f0, n0, t0);

    f0 = s_fail; n0 = s_n; t0 = xTaskGetTickCount();
    wifi_known_list_t *l = malloc(sizeof *l);
    T(l != NULL);
    if (l) {
        T(wifi_known_forget_all());
        /* SYNC 093f5309: wifi_known_remember() gained the network's kind (wifi_known_auth_t) */
        T(wifi_known_remember("p2-netA", "passA", WIFI_KNOWN_AUTH_PSK, 0)
          && wifi_known_remember("p2-netB", "passB", WIFI_KNOWN_AUTH_PSK, 1)
          && wifi_known_remember("p2-netC", "", WIFI_KNOWN_AUTH_OPEN, 0));
        T(wifi_known_load(l) == 3 && !strcmp(l->nets[0].ssid, "p2-netC") && l->nets[1].hidden
          && !strcmp(l->nets[2].password, "passA"));
        T(wifi_known_forget("p2-netB") && wifi_known_load(l) == 2);
        T(wifi_known_forget_all() && wifi_known_load(l) == 0);
        wifi_known_wipe(l);
        free(l);
    }
    section("wifi_known + cJSON (upstream)", f0, n0, t0);

    f0 = s_fail; n0 = s_n; t0 = xTaskGetTickCount();
    T(diagnostic_log_init());
    diagnostic_log_clear();
    ESP_LOGI("link.p2", "diag capture %d", 7);
    ESP_LOGI("other.p2", "not captured");
    diagnostic_log_snapshot_t s;
    T(diagnostic_log_snapshot(&s) && s.data && strstr(s.data, "link.p2: diag capture 7") && !strstr(s.data, "not captured"));
    diagnostic_log_snapshot_free(&s);
    diagnostic_log_clear();
    section("diagnostic_log 4 KB ring", f0, n0, t0);

    f0 = s_fail; n0 = s_n; t0 = xTaskGetTickCount();
    printf("[p2]   node_id=%s ble_name=%s mac=%s sdk_token=%s\r\n", identity_node_id(), identity_ble_name(),
           identity_mac(), identity_sdk_token() ? "set" : "none");
    /* SYNC 093f5309: upstream default identity (MUSE_NODE_ID_PREFIX not defined): a device that is not set up reads
     * gadget-XXXXXX; one set up by a sync1/sync2 build keeps its stored homelink-XXXXXX. */
    T((strlen(identity_node_id()) == 13 && !strncmp(identity_node_id(), "gadget-", 7))
      || (strlen(identity_node_id()) == 15 && !strncmp(identity_node_id(), "homelink-", 9)));
    T(strcmp(identity_mac(), "00:00:00:00:00:00") != 0);
    section("identity (MAC from OTP)", f0, n0, t0);

    printf("[p2] heap free before %u B, after %u B (delta %d B); stack left %u words\r\n", (unsigned)heap0,
           (unsigned)kfree_size(0), (int)heap0 - (int)kfree_size(0), (unsigned)uxTaskGetStackHighWaterMark(NULL));
    printf("[p2] RESULT: %s (%d checks, %d failed)\r\n", s_fail ? "FAIL" : "ALL PASS", s_n, s_fail);
    return s_fail ? -1 : 0;
}

static int p2_persist_cmd(int argc, char **argv) {
    ensure_init();
    char buf[48];
    if (argc == 2 && !strcmp(argv[1], "set")) {
        snprintf(buf, sizeof buf, "written-at-%lu-ms", (unsigned long)(xTaskGetTickCount() * portTICK_PERIOD_MS));
        bool ok = config_set_str("p2_persist", buf);
        printf("[p2] set p2_persist=\"%s\" -> %s. Now power-cycle the board, then run: p2_persist get\r\n", buf, ok ? "OK" : "FAILED");
        return ok ? 0 : -1;
    }
    if (argc == 2 && !strcmp(argv[1], "get")) {
        bool ok = config_get_str("p2_persist", buf, sizeof buf);
        printf("[p2] get p2_persist -> %s%s%s\r\n", ok ? "FOUND \"" : "NOT FOUND", ok ? buf : "", ok ? "\"" : "");
        return ok ? 0 : -1;
    }
    if (argc == 2 && !strcmp(argv[1], "del")) {
        bool ok = config_erase_key("p2_persist");
        printf("[p2] del p2_persist -> %s\r\n", ok ? "OK" : "FAILED");
        return ok ? 0 : -1;
    }
    printf("usage: p2_persist set|get|del\r\n");
    return -1;
}

SHELL_CMD_EXPORT_ALIAS(p2_test_cmd, p2_test, HomeLink P2 port layer test on real flash);
SHELL_CMD_EXPORT_ALIAS(p2_persist_cmd, p2_persist, p2_persist set|get|del - power-cycle persistence check);
