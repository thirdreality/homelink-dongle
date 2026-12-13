/* Host-only stand-ins for the few FreeRTOS types/constants hl_heap_guard uses (HL_PORT_HOST builds only). */
#ifndef HL_HOST_FREERTOS_TYPES_H
#define HL_HOST_FREERTOS_TYPES_H
#include <stdint.h>
typedef long BaseType_t;
typedef unsigned long UBaseType_t;
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef uint32_t StackType_t; /* rv32 target: 4-byte stack words */
typedef struct { uint8_t opaque[104]; } StaticTask_t;
#define pdPASS 1
#define errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY (-1)
#endif
