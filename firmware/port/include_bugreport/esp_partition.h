/* HomeLink-616 ESP-IDF shim for muse/bug_report.c only: the one field it reads (->label). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char label[17];
} esp_partition_t;

#ifdef __cplusplus
}
#endif
