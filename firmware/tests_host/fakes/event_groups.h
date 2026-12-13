#pragma once
#include "FreeRTOS.h"
typedef uint32_t EventBits_t;
typedef struct hl_fake_eg *EventGroupHandle_t;
/* no BITn here on purpose: real FreeRTOS event_groups.h doesn't define them either */
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t b);
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t b);
EventBits_t xEventGroupGetBits(EventGroupHandle_t g);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t b, BaseType_t clear, BaseType_t all, TickType_t t);
