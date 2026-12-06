/* Host test stand-in for the FreeRTOS calls espm_usb.c makes. Single thread,
 * fake tick: a wait that does not succeed advances the tick by its timeout. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
typedef uint32_t TickType_t;
typedef long BaseType_t;
typedef unsigned long UBaseType_t;
typedef struct { int owner; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { 0 }
void stub_enter_critical(portMUX_TYPE *m);
void stub_exit_critical(portMUX_TYPE *m);
#define portENTER_CRITICAL(m) stub_enter_critical(m)
#define portEXIT_CRITICAL(m)  stub_exit_critical(m)
#define pdTRUE 1
#define pdFALSE 0
#define configTICK_RATE_HZ 1000
#define pdMS_TO_TICKS(ms) ((TickType_t)(((TickType_t)(ms) * (TickType_t)configTICK_RATE_HZ) / (TickType_t)1000U))
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define MALLOC_CAP_SPIRAM 1
void *heap_caps_malloc(size_t n, uint32_t caps);
void  heap_caps_free(void *p);
