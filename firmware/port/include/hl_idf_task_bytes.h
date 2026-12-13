/* HomeLink-616: force-included (-include) for the upstream C++ noise files only.
 * ESP-IDF's xTaskCreate takes the stack depth in BYTES; vanilla FreeRTOS (Bouffalo SDK) takes WORDS.
 * task.h is pulled in first (include guard), then calls in the upstream source are converted.
 * P5.4.2: route them through hl_task_create_guarded() (also bytes): task stacks come from OCRAM only and a failed
 * allocation would trip vApplicationMallocFailedHook; the guard refuses instead and upstream's existing
 * "failed to start" path runs (noise_ctrl_connect returns false -> supervisor retries with backoff). */
#pragma once
#include <FreeRTOS.h>
#include <task.h>
#include "hl_heap_guard.h"
#define xTaskCreate(fn, name, bytes, arg, prio, handle) \
    hl_task_create_guarded((fn), (name), (size_t)(bytes), (arg), (prio), (handle))
