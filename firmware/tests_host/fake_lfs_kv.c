/* Host fake of the Bouffalo SDK lfs_kv API (components/fs/littlefs/lfs_kv), in memory.
 * Mirrors the real semantics the NVS shim relies on (read from lfs_kv.c):
 *  - get_blob on a missing key returns 0 and sets *saved_value_len = 0,
 *  - set_blob rejects NULL/empty values (LFS_KV_ERR_ARG), overwrites and truncates existing ones,
 *  - del of a missing key succeeds (idempotent).
 * Fault injection: fake_lfs_kv_fail_next_set / fail_next_del; fake_lfs_kv_full makes sets return ERR_FULL. */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "lfs_kv.h"

#define FAKE_MAX 64
typedef struct { bool used; char key[LFS_KV_KEY_MAX]; unsigned char *val; size_t len; } fake_entry_t;
static fake_entry_t s_e[FAKE_MAX];
static bool s_init;
int fake_lfs_kv_fail_next_set, fake_lfs_kv_fail_next_del, fake_lfs_kv_full, fake_lfs_kv_init_fail;
int fake_lfs_kv_sets, fake_lfs_kv_dels;
/* Real lfs_kv_init fails unless the partition table was loaded first (bflb_mtd_init -> bflb_boot2_init);
 * the board crashed on exactly this on 2026-10-28, so the fake enforces the same ordering. */
static bool s_mtd_ready;
void bflb_mtd_init(void) { s_mtd_ready = true; }

static fake_entry_t *find(const char *k) {
    for (int i = 0; i < FAKE_MAX; i++) if (s_e[i].used && !strcmp(s_e[i].key, k)) return &s_e[i];
    return NULL;
}

lfs_kv_err_t lfs_kv_init(void) {
    if (fake_lfs_kv_init_fail || !s_mtd_ready) return LFS_KV_ERR_INIT_FAILED;
    s_init = true;
    return LFS_KV_OK;
}

size_t lfs_kv_get_blob(const char *key, void *buf, size_t buf_len, size_t *saved) {
    if (saved) *saved = 0;
    if (!s_init || !key) return 0;
    fake_entry_t *e = find(key);
    if (!e) return 0;
    size_t n = 0;
    if (buf && buf_len) { n = buf_len < e->len ? buf_len : e->len; memcpy(buf, e->val, n); }
    if (saved) *saved = e->len;
    return n;
}

size_t lfs_kv_get_blob_offset(const char *key, void *buf, size_t buf_len, size_t *saved, int offset) {
    (void)offset; return lfs_kv_get_blob(key, buf, buf_len, saved);
}

lfs_kv_err_t lfs_kv_set_blob(const char *key, const void *buf, size_t len) {
    if (!s_init) return LFS_KV_ERR_INIT_FAILED;
    if (!key || !buf || len == 0) return LFS_KV_ERR_ARG;
    if (strlen(key) >= LFS_KV_KEY_MAX) return LFS_KV_ERR_NAME;
    if (fake_lfs_kv_fail_next_set) { fake_lfs_kv_fail_next_set = 0; return LFS_KV_ERR_WRITE; }
    if (fake_lfs_kv_full) return LFS_KV_ERR_FULL;
    fake_entry_t *e = find(key);
    if (!e) { for (int i = 0; i < FAKE_MAX && !e; i++) if (!s_e[i].used) e = &s_e[i]; if (!e) return LFS_KV_ERR_FULL;
              memset(e, 0, sizeof(*e)); e->used = true; strcpy(e->key, key); }
    free(e->val); e->val = malloc(len); memcpy(e->val, buf, len); e->len = len; fake_lfs_kv_sets++;
    return LFS_KV_OK;
}

lfs_kv_err_t lfs_kv_del(const char *key) {
    if (!s_init) return LFS_KV_ERR_INIT_FAILED;
    if (!key) return LFS_KV_ERR_ARG;
    if (fake_lfs_kv_fail_next_del) { fake_lfs_kv_fail_next_del = 0; return LFS_KV_ERR_WRITE; }
    fake_entry_t *e = find(key);
    if (e) { free(e->val); memset(e, 0, sizeof(*e)); fake_lfs_kv_dels++; }
    return LFS_KV_OK;
}

lfs_kv_err_t lfs_kv_clear(void) { for (int i = 0; i < FAKE_MAX; i++) { free(s_e[i].val); memset(&s_e[i], 0, sizeof(s_e[i])); } return LFS_KV_OK; }
lfs_kv_err_t lfs_kv_print(void) { return LFS_KV_OK; }
lfs_kv_err_t lfs_kv_foreach(lfs_kv_foreach_cb_t cb, void *arg) {
    for (int i = 0; i < FAKE_MAX; i++) if (s_e[i].used) { lfs_kv_err_t r = cb(s_e[i].key, arg); if (r != LFS_KV_OK) return r; }
    return LFS_KV_OK;
}
/* raw access for tests */
const unsigned char *fake_lfs_kv_raw(const char *key, size_t *len) { fake_entry_t *e = find(key); if (len) *len = e ? e->len : 0; return e ? e->val : NULL; }
void fake_lfs_kv_put_raw(const char *key, const void *v, size_t len) { int f = fake_lfs_kv_full; fake_lfs_kv_full = 0; lfs_kv_set_blob(key, v, len); fake_lfs_kv_full = f; }
