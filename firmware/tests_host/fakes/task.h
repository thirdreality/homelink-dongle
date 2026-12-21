#pragma once
#include "FreeRTOS.h"
UBaseType_t uxTaskGetStackHighWaterMark(void *task);
const char *pcTaskGetName(void *task);
void vTaskDelay(TickType_t t);
void taskENTER_CRITICAL(void);
void taskEXIT_CRITICAL(void);
typedef void (*TaskFunction_t)(void *);
typedef void *TaskHandle_t;  /* SYNC 14aa2e13: muse/helper_task.h names it */
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, void *handle);
/* SYNC 093f5309: upstream log_tee.c / vm_api.c / port/hl_sync_shims.c ask for these; each test defines what it links. */
TaskHandle_t xTaskGetCurrentTaskHandle(void);
BaseType_t xTaskGetSchedulerState(void);
#define taskSCHEDULER_RUNNING 2
BaseType_t xPortIsInsideInterrupt(void);
void vTaskDelete(void *task);  /* P4: test_ble_p4.c implements it (longjmp out of the inline task) */
