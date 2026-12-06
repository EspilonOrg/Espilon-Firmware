#pragma once
#include "freertos/FreeRTOS.h"
typedef struct stub_q *QueueHandle_t;
typedef QueueHandle_t SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
void       vSemaphoreDelete(SemaphoreHandle_t s);
QueueHandle_t xQueueCreate(UBaseType_t depth, UBaseType_t item);
BaseType_t xQueueReceive(void *q, void *out, TickType_t t);
BaseType_t xQueueSend(void *q, const void *item, TickType_t t);
BaseType_t xQueueReset(void *q);
