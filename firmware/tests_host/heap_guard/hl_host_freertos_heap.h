/* Host-only stand-ins for hl_freertos_heap.c (HL_PORT_HOST builds only): records the kmalloc flags, scheduler
 * suspend/resume nesting and hook calls so the test can check the wrapper's contract. */
#ifndef HL_HOST_FREERTOS_HEAP_H
#define HL_HOST_FREERTOS_HEAP_H
#include <stddef.h>
#include <stdint.h>
#define MM_FLAG_HEAP_ANY 0x00000000u
#define MM_FLAG_HEAP_OCRAM_0 0x00000002u
#define configUSE_MALLOC_FAILED_HOOK 1
#define traceMALLOC(p, n) ((void)(p), (void)(n))
void *kmalloc(size_t size, uint32_t flags);
void vTaskSuspendAll(void);
long xTaskResumeAll(void);
void vApplicationMallocFailedHook(void);
#endif
