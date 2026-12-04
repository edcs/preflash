#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

// Queues with nothing in their items, as in FreeRTOS. A mutex here is a binary semaphore
// that starts given, with no owner and no priority inheritance.
typedef QueueHandle_t SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateBinary(void);
SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max_count, UBaseType_t initial_count);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t semaphore, BaseType_t* task_woken);
BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks_to_wait);
UBaseType_t uxSemaphoreGetCount(SemaphoreHandle_t semaphore);
void vSemaphoreDelete(SemaphoreHandle_t semaphore);

// The buffer is the caller's on a device; here the semaphore lives on the host heap, as the
// others do. A missing buffer fails, as configASSERT would stop a device.
static inline SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* buffer) {
  return buffer ? xSemaphoreCreateBinary() : NULL;
}
static inline SemaphoreHandle_t xSemaphoreCreateCountingStatic(UBaseType_t max_count,
                                                               UBaseType_t initial_count,
                                                               StaticSemaphore_t* buffer) {
  return buffer ? xSemaphoreCreateCounting(max_count, initial_count) : NULL;
}
static inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t* buffer) {
  return buffer ? xSemaphoreCreateMutex() : NULL;
}

#ifdef __cplusplus
}
#endif
