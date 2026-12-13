#pragma once
#include "FreeRTOS.h"
UBaseType_t uxTaskGetStackHighWaterMark(void *task);
const char *pcTaskGetName(void *task);
void vTaskDelay(TickType_t t);
void taskENTER_CRITICAL(void);
void taskEXIT_CRITICAL(void);
typedef void (*TaskFunction_t)(void *);
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, void *handle);
void vTaskDelete(void *task);  /* P4: test_ble_p4.c implements it (longjmp out of the inline task) */
