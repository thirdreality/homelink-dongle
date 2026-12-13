/* Host test for the HomeLink P2 port layer: our NVS-on-lfs_kv shim + log/heap/MAC shims, with the UNMODIFIED
 * upstream Muse config_store.c / wifi_known.c / diagnostic_log.c / identity.c / stack_monitor.c running on top.
 * Storage underneath is fake_lfs_kv.c (same API/semantics as the SDK lfs_kv). */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "diagnostic_log.h"
#include "esp_log.h"
#include "esp_log_write.h"
#include "identity.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "semphr.h"
#include "stack_monitor.h"
#include "wifi_known.h"

/* fakes */
TickType_t xTaskGetTickCount(void) { static TickType_t t; return t += 10; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(hl_fake_sem_t)); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)t; if (!s || s->held) return pdFALSE; s->held = 1; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { if (!s || !s->held) abort(); s->held = 0; return pdTRUE; }
UBaseType_t uxTaskGetStackHighWaterMark(void *t) { (void)t; return 700; }
const char *pcTaskGetName(void *t) { (void)t; return "test"; }
extern int fake_lfs_kv_fail_next_set, fake_lfs_kv_fail_next_del, fake_lfs_kv_full, fake_lfs_kv_dels;
const unsigned char *fake_lfs_kv_raw(const char *key, size_t *len);
void fake_lfs_kv_put_raw(const char *key, const void *v, size_t len);

static int g_fail, g_n;
#define CHECK(cond) do { g_n++; if (!(cond)) { g_fail++; printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void test_nvs_contract(void) {
    nvs_handle_t h;
    CHECK(nvs_open("homehub", NVS_READWRITE, &h) == ESP_ERR_NVS_NOT_INITIALIZED);   /* before init */
    CHECK(nvs_flash_init_partition(NVS_DEFAULT_PART_NAME) == ESP_OK);
    CHECK(nvs_open("bad.ns", NVS_READWRITE, &h) == ESP_ERR_NVS_INVALID_NAME);
    CHECK(nvs_open("sixteen_chars_ns", NVS_READWRITE, &h) == ESP_ERR_NVS_INVALID_NAME);
    CHECK(nvs_open("homehub", NVS_READWRITE, &h) == ESP_OK);

    char buf[32];
    size_t len = sizeof buf;
    CHECK(nvs_get_str(h, "ssid", buf, &len) == ESP_ERR_NVS_NOT_FOUND);
    CHECK(nvs_set_str(h, "ssid", "HL-Test") == ESP_OK && nvs_commit(h) == ESP_OK);
    size_t rawlen = 0;
    const unsigned char *raw = fake_lfs_kv_raw("homehub.ssid", &rawlen);
    CHECK(raw && rawlen == 8 && raw[7] == '\0' && !memcmp(raw, "HL-Test", 7));      /* stored with NUL, ns.key */
    len = 0;
    CHECK(nvs_get_str(h, "ssid", NULL, &len) == ESP_OK && len == 8);                /* probe */
    memset(buf, 'X', sizeof buf); len = 5;
    CHECK(nvs_get_str(h, "ssid", buf, &len) == ESP_ERR_NVS_INVALID_LENGTH && len == 8 && buf[0] == 'X');
    len = sizeof buf;
    CHECK(nvs_get_str(h, "ssid", buf, &len) == ESP_OK && len == 8 && !strcmp(buf, "HL-Test"));
    CHECK(nvs_set_str(h, "ssid", "a") == ESP_OK);                                   /* overwrite shorter */
    len = sizeof buf;
    CHECK(nvs_get_str(h, "ssid", buf, &len) == ESP_OK && len == 2 && !strcmp(buf, "a"));
    CHECK(nvs_set_str(h, "empty", "") == ESP_OK);                                   /* empty string = 1 byte NUL */
    len = sizeof buf;
    CHECK(nvs_get_str(h, "empty", buf, &len) == ESP_OK && len == 1 && buf[0] == '\0');
    CHECK(nvs_erase_key(h, "nokey") == ESP_ERR_NVS_NOT_FOUND);
    CHECK(nvs_erase_key(h, "ssid") == ESP_OK);
    len = sizeof buf;
    CHECK(nvs_get_str(h, "ssid", buf, &len) == ESP_ERR_NVS_NOT_FOUND);
    CHECK(nvs_set_str(h, "sixteen_chars_k", "v") == ESP_OK);                        /* 15 chars ok */
    CHECK(nvs_set_str(h, "sixteen_chars_ky", "v") == ESP_ERR_NVS_KEY_TOO_LONG);    /* 16 chars */
    CHECK(nvs_set_str(h, "a.b", "v") == ESP_ERR_NVS_INVALID_NAME);
    CHECK(nvs_set_str(h, "a/b", "v") == ESP_ERR_NVS_INVALID_NAME);

    fake_lfs_kv_put_raw("homehub.corrupt", "abc", 3);                               /* no NUL */
    len = sizeof buf;
    CHECK(nvs_get_str(h, "corrupt", buf, &len) == ESP_FAIL);
    fake_lfs_kv_put_raw("homehub.corrupt2", "ab\0c\0", 5);                          /* embedded NUL */
    len = sizeof buf;
    CHECK(nvs_get_str(h, "corrupt2", buf, &len) == ESP_FAIL);

    fake_lfs_kv_full = 1;
    CHECK(nvs_set_str(h, "k", "v") == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    fake_lfs_kv_full = 0;
    fake_lfs_kv_fail_next_set = 1;
    CHECK(nvs_set_str(h, "k", "v") == ESP_FAIL);

    nvs_handle_t ro, o2;
    CHECK(nvs_open("homehub", NVS_READONLY, &ro) == ESP_OK);
    CHECK(nvs_set_str(ro, "k", "v") == ESP_ERR_NVS_READ_ONLY && nvs_erase_key(ro, "empty") == ESP_ERR_NVS_READ_ONLY);
    CHECK(nvs_open("other", NVS_READWRITE, &o2) == ESP_OK);
    len = sizeof buf;
    CHECK(nvs_get_str(o2, "empty", buf, &len) == ESP_ERR_NVS_NOT_FOUND);            /* namespace isolation */
    nvs_handle_t x, y;
    CHECK(nvs_open("n4", NVS_READONLY, &x) == ESP_OK);                              /* 4 handles in use */
    CHECK(nvs_open("n5", NVS_READONLY, &y) == ESP_ERR_NO_MEM);
    nvs_close(x);
    CHECK(nvs_open("n5", NVS_READONLY, &y) == ESP_OK);
    nvs_close(y); nvs_close(ro); nvs_close(o2);
    CHECK(nvs_get_str(ro, "empty", buf, &len) == ESP_ERR_NVS_INVALID_HANDLE);       /* closed handle */
    CHECK(nvs_erase_key(h, "empty") == ESP_OK && nvs_erase_key(h, "sixteen_chars_k") == ESP_OK);
    nvs_close(h);
    CHECK(nvs_get_str(0, "x", buf, &len) == ESP_ERR_NVS_INVALID_HANDLE);
}

static void test_config_store(void) {
    config_store_init();                                                            /* upstream code, plaintext path */
    char buf[64];
    CHECK(config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND);
    CHECK(!config_is_provisioned() && !config_setup_complete());
    CHECK(config_set_str("access_token", "tok123") && config_set_str("vm_url", "wss://vm"));
    CHECK(config_get_str("access_token", buf, sizeof buf) && !strcmp(buf, "tok123"));
    CHECK(!config_get_str("access_token", buf, 4));                                 /* too small -> false */
    CHECK(config_key_lookup("access_token") == CONFIG_KEY_FOUND && config_is_provisioned());
    CHECK(config_mark_setup_complete() && config_setup_complete());
    CHECK(config_set_str("ssid", "HL-Test") && config_set_str("password", "pw"));
    CHECK(config_set_str("device_k", "keep"));                                      /* device-level key */
    CHECK(config_clear_pairing());
    CHECK(config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND && config_key_lookup("ssid") == CONFIG_KEY_FOUND);
    CHECK(config_set_str("access_token", "tok2"));
    fake_lfs_kv_fail_next_del = 1;                                                  /* one erase fails */
    CHECK(!config_clear_setup());                                                   /* must report failure */
    CHECK(config_clear_setup());                                                    /* retry succeeds */
    CHECK(config_key_lookup("ssid") == CONFIG_KEY_NOT_FOUND && config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND
          && !config_setup_complete());
    CHECK(config_get_str("device_k", buf, sizeof buf) && !strcmp(buf, "keep"));    /* preserved */
    CHECK(config_erase_key("device_k") && config_erase_key("device_k"));           /* idempotent (NOT_FOUND ok) */
}

static void test_wifi_known(void) {
    wifi_known_init();
    wifi_known_list_t *l = malloc(sizeof *l);
    CHECK(wifi_known_load(l) == 0);
    CHECK(wifi_known_remember("netA", "passA", 0));
    CHECK(wifi_known_remember("netB", "passB", 1));
    CHECK(wifi_known_remember("netC", "", 0));
    CHECK(wifi_known_load(l) == 3);
    CHECK(!strcmp(l->nets[0].ssid, "netC") && !strcmp(l->nets[1].ssid, "netB") && !strcmp(l->nets[2].ssid, "netA"));
    CHECK(l->nets[1].hidden && !l->nets[0].hidden && !strcmp(l->nets[2].password, "passA"));
    size_t n = 0;
    const unsigned char *raw = fake_lfs_kv_raw("homehub.wifi_others", &n);          /* persisted JSON, NUL-terminated */
    CHECK(raw && n > 2 && raw[n - 1] == '\0' && strstr((const char *)raw, "\"netB\"") && strstr((const char *)raw, "\"h\":true"));
    CHECK(wifi_known_remember("netA", "passA2", -1));                               /* move to front, keep hidden */
    CHECK(wifi_known_load(l) == 3 && !strcmp(l->nets[0].ssid, "netA") && !strcmp(l->nets[0].password, "passA2"));
    CHECK(wifi_known_forget("netB"));
    CHECK(wifi_known_load(l) == 2);
    CHECK(wifi_known_forget_all());
    CHECK(wifi_known_load(l) == 0);
    CHECK(config_key_lookup("ssid") == CONFIG_KEY_NOT_FOUND && config_key_lookup("wifi_others") == CONFIG_KEY_NOT_FOUND);
    wifi_known_wipe(l);
    free(l);
}

static int g_sink_lines;
static int count_sink(const char *fmt, va_list ap) { (void)fmt; (void)ap; g_sink_lines++; return 0; }

static void test_diagnostic_log_and_misc(void) {
    CHECK(DIAGNOSTIC_LOG_CAPACITY_BYTES == 4096);                                   /* port override took effect */
    esp_log_set_vprintf(count_sink);                                                /* stand-in console */
    CHECK(diagnostic_log_init());
    ESP_LOGI("link.test", "hello %d", 42);
    ESP_LOGW("other", "not captured");
    ESP_LOGI("link.heartbeat", "filtered");
    diagnostic_log_snapshot_t s;
    CHECK(diagnostic_log_snapshot(&s));
    CHECK(s.data && strstr(s.data, "link.test: hello 42") && !strstr(s.data, "not captured") && !strstr(s.data, "filtered"));
    CHECK(g_sink_lines == 3);                                                       /* all 3 still reach the console */
    diagnostic_log_snapshot_free(&s);
    for (int i = 0; i < 200; i++) ESP_LOGI("link.fill", "line %03d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", i);
    CHECK(diagnostic_log_snapshot(&s) && s.len <= 4096 && s.overwritten_lines > 0 && strstr(s.data, "line 199"));
    diagnostic_log_snapshot_free(&s);
    diagnostic_log_clear();
    CHECK(diagnostic_log_snapshot(&s) && s.len == 0);
    diagnostic_log_snapshot_free(&s);

    identity_init();
    CHECK(!strcmp(identity_node_id(), "homelink-3025d9") && !strcmp(identity_ble_name(), "MuseGadget-3025D9"));
    CHECK(!strcmp(identity_mac(), "4c:a0:3d:30:25:d9") && identity_sdk_token() == NULL);

    stack_monitor_t sm = STACK_MONITOR_INIT;
    stack_monitor_record(&sm);
    CHECK(sm.minimum_free_bytes == 700 * sizeof(StackType_t));
}

int main(void) {
    test_nvs_contract();
    test_config_store();
    test_wifi_known();
    test_diagnostic_log_and_misc();
    printf("P2 HOST TEST: %d checks, %d failed -> %s\n", g_n, g_fail, g_fail ? "FAIL" : "ALL PASS");
    return g_fail ? 1 : 0;
}
