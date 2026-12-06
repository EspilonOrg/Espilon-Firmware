#pragma once
#include "freertos/FreeRTOS.h"
typedef void *TaskHandle_t;
TickType_t   xTaskGetTickCount(void);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
char        *pcTaskGetName(TaskHandle_t t);
TaskHandle_t xTaskGetHandle(const char *name);
BaseType_t   xTaskNotifyGive(TaskHandle_t t);
uint32_t     ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);
void         vTaskDelay(TickType_t ticks);
