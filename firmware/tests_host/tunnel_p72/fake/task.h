#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task);
const char *pcTaskGetName(TaskHandle_t task);
