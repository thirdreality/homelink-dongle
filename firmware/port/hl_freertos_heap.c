/*
 * HomeLink-616: FreeRTOS pvPortMalloc on ANY heap (OCRAM first, then WRAM), SDK untouched.
 *
 * Why: bouffalo_sdk 2.3.34+ heap_3.c pins pvPortMalloc to kmalloc(size, MM_FLAG_HEAP_OCRAM_0). Every task stack,
 * TCB, queue and semaphore then comes from OCRAM only. Board 2026-11-04 (p6, after ~15 min of hatch 502 reconnects):
 * one ~12 KB Noise session buffer (newlib malloc, OCRAM-first) had drifted from WRAM into OCRAM -> OCRAM largest
 * 1,768 B while WRAM still had 43,296 B free, so even a 4 KB plain-heap task could not be created.
 * The same pin can also starve Wi-Fi manager init of OCRAM on 2.3.37; Bouffalo confirmed that allocating from
 * OCRAM then WRAM again (the 2.3.33 behaviour) is acceptable.
 *
 * How: the app links with -Wl,--wrap=pvPortMalloc (CMakeLists.txt), so every reference to pvPortMalloc in every
 * object/archive (tasks.c, queue.c, SDK libs) resolves here. Same body as heap_3.c except the heap flag:
 * MM_FLAG_HEAP_ANY follows board.c's any_alloc_order {OCRAM, PSRAM, WRAM}. vPortFree is unchanged (kfree finds the
 * owning heap itself). hl_heap_guard.c models this order when it decides whether a task can start.
 */
#include <stddef.h>

#ifndef HL_PORT_HOST
#include "FreeRTOS.h"
#include "task.h"
#include "mm.h"
#else
#include "hl_host_freertos_heap.h" /* tests_host/heap_guard: fake kmalloc + scheduler + hook */
#endif

void *__wrap_pvPortMalloc(size_t xWantedSize);

void *__wrap_pvPortMalloc(size_t xWantedSize) {
    void *pvReturn;

    vTaskSuspendAll();
    {
#if defined(CONFIG_PSRAM) && !defined(HL_PORT_HOST)
        /* P7 / B1: with the PSRAM heap registered, MM_FLAG_HEAP_ANY is OCRAM, PSRAM, WRAM. Task stacks, TCBs and
         * queues stay in internal RAM (a choice, not a measured need: PSRAM is slower, and whether a stack in PSRAM
         * is safe in every context on this chip was never tested), so keep the p6.2 order explicitly: OCRAM, then
         * WRAM. hl_heap_guard.c models this order. */
        pvReturn = kmalloc(xWantedSize, MM_FLAG_HEAP_OCRAM_0);
        if (pvReturn == NULL) {
            pvReturn = kmalloc(xWantedSize, MM_FLAG_HEAP_WRAM_0);
        }
#else
        pvReturn = kmalloc(xWantedSize, MM_FLAG_HEAP_ANY);
#endif
        traceMALLOC(pvReturn, xWantedSize);
    }
    (void)xTaskResumeAll();

#if (configUSE_MALLOC_FAILED_HOOK == 1)
    if (pvReturn == NULL) {
        vApplicationMallocFailedHook();
    }
#endif

    return pvReturn;
}
