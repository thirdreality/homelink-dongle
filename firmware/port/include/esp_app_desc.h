/* HomeLink-616 ESP-IDF shim: app description (upstream reads ->version only). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    char version[32];
    char project_name[32];
} esp_app_desc_t;
const esp_app_desc_t *esp_app_get_description(void);
#ifdef __cplusplus
}
#endif
