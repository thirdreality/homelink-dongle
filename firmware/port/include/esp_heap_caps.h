/* HomeLink-616 ESP-IDF shim: heap_caps -> FreeRTOS heap. BL616CL has no PSRAM, so SPIRAM requests come from
 * internal RAM (callers must keep allocations small; diagnostic_log's 16 KB ring is resized via sdkconfig.h). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MALLOC_CAP_EXEC     (1u << 0)
#define MALLOC_CAP_32BIT    (1u << 1)
#define MALLOC_CAP_8BIT     (1u << 2)
#define MALLOC_CAP_DMA      (1u << 3)
#define MALLOC_CAP_SPIRAM   (1u << 10)
#define MALLOC_CAP_INTERNAL (1u << 11)
#define MALLOC_CAP_DEFAULT  (1u << 12)

void *heap_caps_malloc(size_t size, uint32_t caps);
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps);
void heap_caps_free(void *ptr);
/* SYNC 093f5309: tries each of the num caps in order (ESP-IDF heap_caps_malloc_prefer). */
void *heap_caps_malloc_prefer(size_t size, size_t num, ...);
size_t heap_caps_get_free_size(uint32_t caps);
size_t heap_caps_get_minimum_free_size(uint32_t caps);
size_t heap_caps_get_largest_free_block(uint32_t caps);
void *heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps);
void *heap_caps_aligned_calloc(size_t alignment, size_t n, size_t size, uint32_t caps);

#ifdef __cplusplus
}
#endif
