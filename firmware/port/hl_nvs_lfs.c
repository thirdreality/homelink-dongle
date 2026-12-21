/* HomeLink-616: NVS string API on the Bouffalo SDK LittleFS KV (lfs_kv). Contract: port/include/nvs.h.
 * Host tests link this file against tests_host/fake_lfs_kv.c (same lfs_kv.h API, in memory). */
#include "nvs.h"
#include "nvs_flash.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lfs_kv.h"

#ifndef HL_PORT_HOST
#include "bflb_mtd.h"
#else
void bflb_mtd_init(void);   /* host: provided by tests_host/fake_lfs_kv.c */
#endif

#define HL_NVS_MAX_HANDLES 4
/* lfs_kv stores each key as one file; config values are small, wifi_others JSON is the largest (<=1536 B). */
#define HL_NVS_VALUE_MAX 4000

typedef struct {
    bool used;
    nvs_open_mode_t mode;
    char ns[NVS_NS_NAME_MAX_SIZE];
} hl_nvs_slot_t;

static hl_nvs_slot_t s_slots[HL_NVS_MAX_HANDLES];
static bool s_inited;

static bool valid_name(const char *s, size_t max_with_nul) {
    if (!s || !s[0]) return false;
    size_t n = strnlen(s, max_with_nul);
    if (n >= max_with_nul) return false;
    for (size_t i = 0; i < n; i++) {
        /* '.' separates namespace and key in the KV name; keep it out of both. */
        if (s[i] == '.' || s[i] == '/' || (unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7e) return false;
    }
    return true;
}

static hl_nvs_slot_t *slot_of(nvs_handle_t h) {
    if (h == 0 || h > HL_NVS_MAX_HANDLES) return NULL;
    hl_nvs_slot_t *s = &s_slots[h - 1];
    return s->used ? s : NULL;
}

static esp_err_t kv_name(const hl_nvs_slot_t *s, const char *key, char *out, size_t out_len) {
    if (!valid_name(key, NVS_KEY_NAME_MAX_SIZE)) {
        return (key && strnlen(key, NVS_KEY_NAME_MAX_SIZE) >= NVS_KEY_NAME_MAX_SIZE) ? ESP_ERR_NVS_KEY_TOO_LONG
                                                                                    : ESP_ERR_NVS_INVALID_NAME;
    }
    int n = snprintf(out, out_len, "%s.%s", s->ns, key);
    return (n > 0 && (size_t)n < out_len) ? ESP_OK : ESP_ERR_NVS_KEY_TOO_LONG;
}

static esp_err_t init_backend(void) {
    if (s_inited) return ESP_OK;
    /* Load the flash partition table first. lfs_kv mounts the "PSM" partition via bflb_mtd_open(), which only
     * looks up an in-RAM copy of the table; without this call the lookup fails (magic mismatch) and mount fails.
     * The SDK's own lfs_kv example does the same (examples/easyflash/main.c). Board bring-up 2026-10-28: missing
     * this made config_store_init() hit ESP_ERROR_CHECK -> abort. */
    bflb_mtd_init();
    if (lfs_kv_init() != LFS_KV_OK) return ESP_ERR_NVS_NOT_INITIALIZED;
    s_inited = true;
    return ESP_OK;
}

esp_err_t nvs_flash_init(void) { return init_backend(); }

esp_err_t nvs_flash_init_partition(const char *partition_label) {
    (void)partition_label; /* single KV partition ("PSM") on this platform */
    return init_backend();
}

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode, nvs_handle_t *out_handle) {
    if (!out_handle) return ESP_ERR_INVALID_ARG;
    if (!s_inited) return ESP_ERR_NVS_NOT_INITIALIZED;
    if (!valid_name(namespace_name, NVS_NS_NAME_MAX_SIZE)) return ESP_ERR_NVS_INVALID_NAME;
    for (int i = 0; i < HL_NVS_MAX_HANDLES; i++) {
        if (!s_slots[i].used) {
            s_slots[i].used = true;
            s_slots[i].mode = open_mode;
            snprintf(s_slots[i].ns, sizeof(s_slots[i].ns), "%s", namespace_name);
            *out_handle = (nvs_handle_t)(i + 1);
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

void nvs_close(nvs_handle_t handle) {
    hl_nvs_slot_t *s = slot_of(handle);
    if (s) memset(s, 0, sizeof(*s));
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value, size_t *length) {
    hl_nvs_slot_t *s = slot_of(handle);
    if (!s) return ESP_ERR_NVS_INVALID_HANDLE;
    if (!length) return ESP_ERR_INVALID_ARG;
    char name[LFS_KV_KEY_MAX];
    esp_err_t err = kv_name(s, key, name, sizeof(name));
    if (err != ESP_OK) return err;

    size_t stored = 0;
    (void)lfs_kv_get_blob(name, NULL, 0, &stored);   /* stored == 0 <=> missing (empty values are never written) */
    if (stored == 0) return ESP_ERR_NVS_NOT_FOUND;
    if (stored > HL_NVS_VALUE_MAX) return ESP_FAIL;
    if (!out_value) {
        *length = stored;
        return ESP_OK;
    }
    if (*length < stored) {
        *length = stored;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    size_t got = lfs_kv_get_blob(name, out_value, stored, NULL);
    /* Value must be exactly what nvs_set_str wrote: bytes + one terminating NUL, no embedded NUL. */
    if (got != stored || out_value[stored - 1] != '\0' || strlen(out_value) != stored - 1) {
        memset(out_value, 0, stored);
        return ESP_FAIL;
    }
    *length = stored;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value) {
    hl_nvs_slot_t *s = slot_of(handle);
    if (!s) return ESP_ERR_NVS_INVALID_HANDLE;
    if (s->mode != NVS_READWRITE) return ESP_ERR_NVS_READ_ONLY;
    if (!value) return ESP_ERR_INVALID_ARG;
    char name[LFS_KV_KEY_MAX];
    esp_err_t err = kv_name(s, key, name, sizeof(name));
    if (err != ESP_OK) return err;
    size_t len = strlen(value) + 1;
    if (len > HL_NVS_VALUE_MAX) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    lfs_kv_err_t r = lfs_kv_set_blob(name, value, len);
    if (r == LFS_KV_OK) return ESP_OK;
    return r == LFS_KV_ERR_FULL ? ESP_ERR_NVS_NOT_ENOUGH_SPACE : ESP_FAIL;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
    hl_nvs_slot_t *s = slot_of(handle);
    if (!s) return ESP_ERR_NVS_INVALID_HANDLE;
    if (s->mode != NVS_READWRITE) return ESP_ERR_NVS_READ_ONLY;
    char name[LFS_KV_KEY_MAX];
    esp_err_t err = kv_name(s, key, name, sizeof(name));
    if (err != ESP_OK) return err;
    size_t stored = 0;
    (void)lfs_kv_get_blob(name, NULL, 0, &stored);
    if (stored == 0) return ESP_ERR_NVS_NOT_FOUND;     /* ESP-IDF reports missing keys */
    return lfs_kv_del(name) == LFS_KV_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
    /* lfs_kv_set_blob/del already closed the file, which commits data+metadata to flash. */
    return slot_of(handle) ? ESP_OK : ESP_ERR_NVS_INVALID_HANDLE;
}

/* ---- SYNC 093f5309: blobs (upstream link_events.c keeps its connectivity history in NVS blobs) ---- */
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length) {
    hl_nvs_slot_t *s = slot_of(handle);
    if (!s) return ESP_ERR_NVS_INVALID_HANDLE;
    if (!length) return ESP_ERR_INVALID_ARG;
    char name[LFS_KV_KEY_MAX];
    esp_err_t err = kv_name(s, key, name, sizeof(name));
    if (err != ESP_OK) return err;
    size_t stored = 0;
    (void)lfs_kv_get_blob(name, NULL, 0, &stored);
    if (stored == 0) return ESP_ERR_NVS_NOT_FOUND;
    if (stored > HL_NVS_VALUE_MAX) return ESP_FAIL;
    if (!out_value) {
        *length = stored;
        return ESP_OK;
    }
    if (*length < stored) {
        *length = stored;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    if (lfs_kv_get_blob(name, out_value, stored, NULL) != stored) return ESP_FAIL;
    *length = stored;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length) {
    hl_nvs_slot_t *s = slot_of(handle);
    if (!s) return ESP_ERR_NVS_INVALID_HANDLE;
    if (s->mode != NVS_READWRITE) return ESP_ERR_NVS_READ_ONLY;
    if (!value || !length) return ESP_ERR_INVALID_ARG;
    char name[LFS_KV_KEY_MAX];
    esp_err_t err = kv_name(s, key, name, sizeof(name));
    if (err != ESP_OK) return err;
    if (length > HL_NVS_VALUE_MAX) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    lfs_kv_err_t r = lfs_kv_set_blob(name, value, length);
    if (r == LFS_KV_OK) return ESP_OK;
    return r == LFS_KV_ERR_FULL ? ESP_ERR_NVS_NOT_ENOUGH_SPACE : ESP_FAIL;
}

/* SYNC-STUB: always ESP_ERR_NOT_SUPPORTED. ESP-IDF reports used/free NVS entries; the lfs_kv store (one file per
 * key on the 32 KB PSM partition) has no such count. Consequence: upstream link_events.c treats unreadable stats as
 * "no room" (room_for_credentials), so the connectivity history is NEVER saved to flash on this port - it stays
 * RAM-only and is lost at reboot, exactly as before this sync. That also keeps the 16 "homehub.leNN" slots off the
 * PSM partition until its capacity has been measured on a board. */
esp_err_t nvs_get_stats(const char *part_name, nvs_stats_t *nvs_stats) {
    (void)part_name;
    if (nvs_stats) memset(nvs_stats, 0, sizeof(*nvs_stats));
    return ESP_ERR_NOT_SUPPORTED;
}
