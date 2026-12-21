#pragma once
#include "FreeRTOS.h"
typedef struct { int held; } hl_fake_sem_t;
typedef hl_fake_sem_t *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
void *xSemaphoreGetMutexHolder(SemaphoreHandle_t s);
void vSemaphoreDelete(SemaphoreHandle_t s);         /* SYNC 093f5309: diagnostic_log.c (init failure path) */
#define HL_FAKE_HAS_VSEMAPHOREDELETE 1 /* SYNC 093f5309: log_tee.c (re-entry check) */
