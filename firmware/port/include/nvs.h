/* HomeLink-616 ESP-IDF shim: NVS string API on top of the Bouffalo SDK LittleFS KV (lfs_kv, "PSM" partition).
 * Only what the ported Muse files use. Semantics kept from ESP-IDF:
 *  - strings are stored WITH the trailing NUL (nvs_get_str length includes it),
 *  - nvs_get_str(out=NULL) probes the required length,
 *  - too-small buffer -> ESP_ERR_NVS_INVALID_LENGTH (out untouched),
 *  - missing key -> ESP_ERR_NVS_NOT_FOUND, erase of missing key -> ESP_ERR_NVS_NOT_FOUND,
 *  - writes are durable when nvs_commit() returns (lfs_kv closes/commits each write, so commit is a no-op).
 * Namespaces map to a "<ns>.<key>" KV name; NVS key limit is 15 chars, so names always fit LFS_KV_KEY_MAX. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_ERR_NVS_BASE              0x1100
#define ESP_ERR_NVS_NOT_INITIALIZED   (ESP_ERR_NVS_BASE + 0x01)
#define ESP_ERR_NVS_NOT_FOUND         (ESP_ERR_NVS_BASE + 0x02)
#define ESP_ERR_NVS_READ_ONLY         (ESP_ERR_NVS_BASE + 0x04)
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE  (ESP_ERR_NVS_BASE + 0x05)
#define ESP_ERR_NVS_INVALID_NAME      (ESP_ERR_NVS_BASE + 0x06)
#define ESP_ERR_NVS_INVALID_HANDLE    (ESP_ERR_NVS_BASE + 0x07)
#define ESP_ERR_NVS_KEY_TOO_LONG      (ESP_ERR_NVS_BASE + 0x0a)
#define ESP_ERR_NVS_INVALID_LENGTH    (ESP_ERR_NVS_BASE + 0x0c)
#define ESP_ERR_NVS_NO_FREE_PAGES     (ESP_ERR_NVS_BASE + 0x0d)
#define ESP_ERR_NVS_NEW_VERSION_FOUND (ESP_ERR_NVS_BASE + 0x10)

#define NVS_KEY_NAME_MAX_SIZE 16      /* incl. NUL, same as ESP-IDF */
#define NVS_NS_NAME_MAX_SIZE  16

typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode, nvs_handle_t *out_handle);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value, size_t *length);
esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key);
/* SYNC 093f5309 (link_events.c): blobs. Same ESP-IDF length rules as nvs_get_str (probe with out=NULL,
 * ESP_ERR_NVS_INVALID_LENGTH when the buffer is too small). A zero-length blob is refused (lfs_kv cannot tell it
 * from a missing key). */
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length);

/* SYNC 093f5309 (link_events.c): ESP-IDF entry statistics. The lfs_kv store has no "entries"; see nvs_get_stats()
 * in port/hl_nvs_lfs.c (SYNC-STUB). */
typedef struct {
    size_t used_entries;
    size_t free_entries;
    size_t available_entries;
    size_t total_entries;
    size_t namespace_count;
} nvs_stats_t;
esp_err_t nvs_get_stats(const char *part_name, nvs_stats_t *nvs_stats);
esp_err_t nvs_commit(nvs_handle_t handle);

#ifdef __cplusplus
}
#endif
