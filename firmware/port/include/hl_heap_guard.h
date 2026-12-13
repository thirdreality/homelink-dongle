#ifndef HL_HEAP_GUARD_H
#define HL_HEAP_GUARD_H

#include <stdbool.h>
#include <stddef.h>

#ifndef HL_PORT_HOST
#include "FreeRTOS.h"
#include "task.h"
#else
#include "hl_host_freertos_types.h" /* tests_host/heap_guard */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* TCB bytes xTaskCreate() allocates right after the stack (objdump of build_p5_4_1: pvPortMalloc(104)). */
#define HL_TCB_BYTES 104u
/* hl_task_create_guarded(): retry once after this wait (lets the idle task free a just-deleted task's stack). */
#define HL_GUARD_IDLE_WAIT_MS 20u
/* Reset once OCRAM has refused product tasks this many times over at least this long (board re-joins in ~10-14 s). */
#define HL_GUARD_RESET_AFTER_REFUSALS 3u
#define HL_GUARD_RESET_AFTER_MS 120000u

/* p6.2: pvPortMalloc is wrapped to kmalloc(MM_FLAG_HEAP_ANY) (port/hl_freertos_heap.c): OCRAM first, then WRAM.
 * WRAM (83.5 KB heap) is also Wi-Fi's pool (wl80211 kmalloc WRAM, up to 64 KB), so the guard only lets a task stack
 * land in WRAM if at least this much WRAM stays free afterwards. 16 KB is a chosen margin, NOT a measured Wi-Fi peak. */
#define HL_GUARD_WRAM_RESERVE 16384u

/* Bytes of ONE free block (in one heap) that guarantees xTaskCreate()'s stack + TCB allocations both succeed (SDK
 * TLSF). Conservative: the real TCB may also come from the other heap. */
size_t hl_heap_required(size_t stack_bytes, size_t tcb_bytes);
size_t hl_heap_required_for_stack(size_t stack_bytes);

/* Largest free block of the OCRAM heap (where task stacks/TCBs come from) and of the WRAM heap. */
size_t hl_heap_ocram_largest(void);
size_t hl_heap_wram_largest(void);

/* True when a task with `stack_bytes` of stack can be created without tripping vApplicationMallocFailedHook:
 * OCRAM has a block for it, or WRAM has one AND keeps HL_GUARD_WRAM_RESERVE free after it. */
bool hl_task_stack_fits(size_t stack_bytes, size_t *ocram_largest_out);
/* Same decision for a precomputed need; reports both largest blocks (either pointer may be NULL). */
bool hl_heap_fits(size_t need, size_t *ocram_largest_out, size_t *wram_largest_out);

/* xTaskCreate() for product paths, stack in BYTES. Refuses (errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY, logged) instead
 * of letting the allocation fail; resets the board if OCRAM stays exhausted (see HL_GUARD_RESET_*).
 * P5.4.4: tasks that own a static stack slot (see hl_heap_guard.c) are created with xTaskCreateStatic() first and only
 * fall back to the heap path above when their slot is still in use. */
BaseType_t hl_task_create_guarded(TaskFunction_t fn, const char *name, size_t stack_bytes, void *arg,
                                  UBaseType_t prio, TaskHandle_t *handle);

/* P5.4.4 static stack slots (in .bss, i.e. carved out of OCRAM at link time, immune to heap fragmentation). */
#define HL_SLOT_STACK_BYTES 12288u
/* Max wait for the idle task to release a slot whose previous owner just deleted itself. */
#define HL_SLOT_WAIT_MS 200u
/* True if `name` could be started now: its slot is free, or OCRAM has a block for the heap path. */
bool hl_task_can_start(const char *name, size_t stack_bytes, size_t *ocram_largest_out);
/* Called from FreeRTOS prvDeleteTCB() via portCLEAN_UP_TCB (FreeRTOSConfig.h) once a task's TCB is being reclaimed:
 * from then on its stack is no longer used, so a static slot can be handed out again. Must not allocate or block. */
void hl_task_static_cleanup(void *tcb);
/* Slot usage for status output: number of slots, and how many creates went static / heap / were refused. */
void hl_task_slot_stats(unsigned *busy_mask, unsigned *static_ok, unsigned *heap_ok, unsigned *refused);

#ifdef __cplusplus
}
#endif

#endif
