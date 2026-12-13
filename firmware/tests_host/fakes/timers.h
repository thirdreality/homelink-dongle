#pragma once
#include "FreeRTOS.h"
typedef struct hl_fake_tmr *TimerHandle_t;
typedef void (*TimerCallbackFunction_t)(TimerHandle_t);
TimerHandle_t xTimerCreate(const char *n, TickType_t period, UBaseType_t reload, void *id, TimerCallbackFunction_t cb);
BaseType_t xTimerChangePeriod(TimerHandle_t t, TickType_t period, TickType_t wait);
BaseType_t xTimerStop(TimerHandle_t t, TickType_t wait);
