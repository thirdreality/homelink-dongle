/* HomeLink-616 ESP-IDF shim (upstream sync 14aa2e13): what upstream muse_stack.h needs from ESP-IDF's FreeRTOS
 * additions. Single core here: the core argument is dropped. Stack depth is BYTES in ESP-IDF; the call goes through
 * hl_task_create_guarded() (bytes, OCRAM check), the same route hl_idf_task_bytes.h gives plain xTaskCreate. */
#pragma once
#include <FreeRTOS.h>
#include <task.h>
#include "hl_heap_guard.h"

#ifndef tskNO_AFFINITY
#define tskNO_AFFINITY ((BaseType_t)0x7FFFFFFF)
#endif
#ifndef xTaskCreatePinnedToCore
#define xTaskCreatePinnedToCore(fn, name, bytes, arg, prio, handle, core) \
    ((void)(core), hl_task_create_guarded((fn), (name), (size_t)(bytes), (arg), (prio), (handle)))
#endif
