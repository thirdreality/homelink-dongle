/* Host FreeRTOS fake for the P7.2 tunnel test (single thread; see test_tunnel_p72.c). */
#pragma once
#include <stdint.h>
#include <stdlib.h>
typedef uint32_t TickType_t;
typedef uint32_t UBaseType_t;
typedef int32_t BaseType_t;
typedef uint32_t StackType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(x) ((TickType_t)(x))
TickType_t xTaskGetTickCount(void);
