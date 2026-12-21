/* HomeLink-616: force-included (-include) for upstream muse/bug_report.c only, which stays byte-identical.
 * ESP-IDF's xTaskCreate takes the stack depth in BYTES; vanilla FreeRTOS (Bouffalo SDK) takes WORDS, and task
 * stacks come from OCRAM only. bug_report.c's one xTaskCreate (12288-byte "bug_report" task) is routed to
 * hl_bug_report_task_create() in port/hl_bug_report_port.c. */
#pragma once
#include <stddef.h>
#include <FreeRTOS.h>
#include <task.h>

BaseType_t hl_bug_report_task_create(TaskFunction_t fn, const char *name, size_t stack_bytes, void *arg,
                                     UBaseType_t prio, TaskHandle_t *handle);

#define xTaskCreate(fn, name, bytes, arg, prio, handle) \
    hl_bug_report_task_create((fn), (name), (size_t)(bytes), (arg), (prio), (handle))
