#pragma once
#include "FreeRTOS.h"
typedef struct { int held; } hl_fake_sem_t;
typedef hl_fake_sem_t *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
